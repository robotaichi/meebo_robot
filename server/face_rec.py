import json
import time
import threading
import logging
from pathlib import Path
import cv2
import numpy as np
from config import (
    USER_NAME,
    FACE_SIMILARITY_THRESHOLD,
    FACE_ABSENCE_SEC,
    FACE_CONFIRM_FRAMES,
)

log = logging.getLogger("miibo.face")

_BASE = Path(__file__).parent
_MODELS_DIR = _BASE / "models"
_DATA_DIR = _BASE / "face_data"
_FACES_FILE = _DATA_DIR / "faces.json"
_YUNET_PATH = _MODELS_DIR / "face_detection_yunet_2023mar.onnx"
_SFACE_PATH = _MODELS_DIR / "face_recognition_sface_2021dec.onnx"


def _l2_normalize(vec: np.ndarray) -> np.ndarray:
    v = vec.astype(np.float32).reshape(-1)
    n = float(np.linalg.norm(v))
    return (v / n) if n > 1e-8 else v


class FaceRecognizer:
    """
    高速リアルタイム顔認識エンジン (OpenCV YuNet + SFace 128次元 + セントロイド統合 + EMA ヒステリシス)。
    ・複数ユーザー登録＆即時挨拶対応
    ・暗い環境のみ自動 CLAHE 補正 (通常照度では余計な前処理を省略して高速化)
    ・Web UI プレビューへリアルタイム顔枠・信頼度・FPS・ビジョン解析オーバーレイを描画
    """

    def __init__(self):
        _DATA_DIR.mkdir(parents=True, exist_ok=True)
        self._lock = threading.Lock()
        self.threshold = FACE_SIMILARITY_THRESHOLD
        self.absence_sec = FACE_ABSENCE_SEC
        self.confirm_frames = FACE_CONFIRM_FRAMES

        # OpenCV モデル読み込み (高FPS向けに score_threshold=0.60, top_k=6)
        self._detector = cv2.FaceDetectorYN.create(
            str(_YUNET_PATH), "", (320, 240), score_threshold=0.60, nms_threshold=0.3, top_k=6
        )
        self._recognizer = cv2.FaceRecognizerSF.create(str(_SFACE_PATH), "")
        self._clahe = cv2.createCLAHE(clipLimit=2.4, tileGridSize=(8, 8))

        # 登録済み顔特徴量: {name: [np.ndarray(1, 128, float32), ...]}
        self._db: dict[str, list[np.ndarray]] = {}
        # 高速 NumPy マッチング用キャッシュ: {name: (mat[N,128], centroid[128])}
        self._norm_cache: dict[str, tuple[np.ndarray, np.ndarray]] = {}
        self._load_db()

        # 最新カメラフレーム & 認識状態 (Web UI 表示 & 視覚 Q&A 用)
        self.latest_raw_jpeg: bytes | None = None
        self.latest_raw_ts: float = 0.0
        self.latest_annotated_jpeg: bytes | None = None
        self.latest_result: dict = {
            "faces": [],
            "recognized_name": None,
            "best_score": 0.0,
            "present": False,
            "fps": 0.0,
            "timestamp": 0.0,
        }

        # リアルタイム安定化トラッカー (EMA スコア + ヒステリシス + 複数人在席管理)
        self._ema_scores: dict[str, float] = {}
        self._present_map: dict[str, bool] = {}
        self._hits_map: dict[str, int] = {}
        self._last_seen_map: dict[str, float] = {}
        self._last_greet_map: dict[str, float] = {}
        self._last_frame_ts: float = 0.0
        self._fps_ema: float = 0.0

    def _rebuild_cache(self):
        cache: dict[str, tuple[np.ndarray, np.ndarray]] = {}
        for name, vecs in self._db.items():
            if not vecs:
                continue
            normed = np.stack([_l2_normalize(v) for v in vecs], axis=0)
            centroid = _l2_normalize(normed.mean(axis=0))
            cache[name] = (normed, centroid)
        self._norm_cache = cache

    def _load_db(self):
        if not _FACES_FILE.exists():
            self._db = {}
            self._norm_cache = {}
            return
        try:
            data = json.loads(_FACES_FILE.read_text(encoding="utf-8"))
            loaded = {}
            for name, vecs in data.items():
                loaded[name] = [np.array(v, dtype=np.float32).reshape(1, -1) for v in vecs]
            self._db = loaded
            self._rebuild_cache()
            total = sum(len(v) for v in self._db.values())
            log.info(f"Loaded {total} face template(s) for {list(self._db.keys())}")
        except Exception as e:
            log.error(f"Failed to load faces.json: {e}")
            self._db = {}
            self._norm_cache = {}

    def _save_db(self):
        serializable = {
            name: [v.flatten().tolist() for v in vecs]
            for name, vecs in self._db.items()
        }
        _FACES_FILE.write_text(
            json.dumps(serializable, ensure_ascii=False, indent=2),
            encoding="utf-8",
        )
        self._rebuild_cache()

    def list_registered(self) -> dict[str, int]:
        with self._lock:
            return {name: len(vecs) for name, vecs in self._db.items()}

    def clear_registered(self, name: str | None = None):
        with self._lock:
            if name:
                self._db.pop(name, None)
                self._present_map.pop(name, None)
                self._hits_map.pop(name, None)
                self._ema_scores.pop(name, None)
            else:
                self._db.clear()
                self._present_map.clear()
                self._hits_map.clear()
                self._ema_scores.clear()
            self._save_db()

    def reset_presence(self):
        """不在状態へリセット（次回の顔認識で即おかえり挨拶が発動する）。"""
        with self._lock:
            self._present_map.clear()
            self._hits_map.clear()
            self._last_greet_map.clear()
            self._ema_scores.clear()
            log.info("Presence reset to ABSENT (ready to greet on next detection)")

    def get_active_face_name(self, max_age_sec: float = 5.0) -> str | None:
        """直近数秒以内にカメラで認識されたユーザー名を返す。"""
        with self._lock:
            ts = float(self.latest_result.get("timestamp") or 0.0)
            if (time.time() - ts) <= max_age_sec:
                return self.latest_result.get("recognized_name")
            return None

    def get_visual_face_summary(self) -> str:
        """視覚 Q&A (VLM) 向けの最新顔認識サマリー文字列を返す。"""
        with self._lock:
            r = self.latest_result or {}
            if (time.time() - float(r.get("timestamp") or 0.0)) > 6.0:
                return ""
            faces = r.get("faces") or []
            if not faces:
                return "カメラに人の顔は検出されていません"
            names = [f["name"] for f in faces if f.get("name") and f["name"] != "unknown"]
            if names:
                return f"検出人数={len(faces)}人、登録済みの顔={', '.join(names)}"
            return f"検出人数={len(faces)}人（未登録の顔）"

    def _decode_image(self, jpeg_bytes: bytes) -> np.ndarray | None:
        arr = np.frombuffer(jpeg_bytes, dtype=np.uint8)
        return cv2.imdecode(arr, cv2.IMREAD_COLOR)

    def _detect_faces(self, img: np.ndarray) -> np.ndarray | None:
        h, w = img.shape[:2]
        self._detector.setInputSize((w, h))
        _, faces = self._detector.detect(img)
        if faces is not None and len(faces) > 0:
            return faces

        # 暗い環境 (平均輝度 < 85) のみ CLAHE 強調で再検出 (通常照度での余計なコストを削減)
        if float(img.mean()) < 85.0:
            lab = cv2.cvtColor(img, cv2.COLOR_BGR2LAB)
            l_ch, a_ch, b_ch = cv2.split(lab)
            enhanced = cv2.cvtColor(cv2.merge((self._clahe.apply(l_ch), a_ch, b_ch)), cv2.COLOR_LAB2BGR)
            _, faces = self._detector.detect(enhanced)
            if faces is not None and len(faces) > 0:
                return faces
        return None

    def _extract_feature(self, img: np.ndarray, face_row: np.ndarray) -> np.ndarray:
        aligned = self._recognizer.alignCrop(img, face_row)
        feat = self._recognizer.feature(aligned)
        return feat.copy()

    def _match_feature(self, feat: np.ndarray) -> tuple[str | None, float]:
        if not self._norm_cache:
            return None, 0.0
        q = _l2_normalize(feat)
        best_name = None
        best_score = 0.0
        for name, (mat, centroid) in self._norm_cache.items():
            # 各テンプレートとの最大コサイン類似度(重み0.65) + セントロイド類似度(重み0.35)
            sims = mat @ q
            max_sim = float(np.max(sims))
            cen_sim = float(np.dot(centroid, q))
            fused = 0.65 * max_sim + 0.35 * cen_sim
            # EMA スムージングで角度ブレによる一瞬のスコア低下を吸収
            prev_ema = self._ema_scores.get(name, fused)
            smooth = 0.60 * fused + 0.40 * prev_ema
            self._ema_scores[name] = smooth
            score = max(fused, smooth)
            if score > best_score:
                best_score = score
                best_name = name

        if best_name is None:
            return None, 0.0
        # ヒステリシス: 一度在席確定した相手は閾値 -0.05 まで安定維持
        eff_thresh = (self.threshold - 0.05) if self._present_map.get(best_name, False) else self.threshold
        if best_score >= eff_thresh:
            return best_name, best_score
        return None, best_score

    def _evaluate_face_quality(self, img: np.ndarray, faces: np.ndarray | None) -> dict:
        """
        登録に十分な品質で顔がはっきり写っているかを判定する。
        返り値: {"ok": bool, "hint": CoreS3短縮ヒント, "voice": 音声案内, "best_face": row|None}
        """
        if faces is None or len(faces) == 0:
            return {
                "ok": False,
                "hint": "顔を枠にうつしてね",
                "voice": "顔が見つからなかったよ！画面の枠の中に正面の顔を映して、もう一度「とうろく」ボタンを押してね！",
                "best_face": None,
            }

        best = max(faces, key=lambda f: float(f[2] * f[3]))
        ih, iw = img.shape[:2]
        x, y, bw, bh = int(best[0]), int(best[1]), int(best[2]), int(best[3])
        conf = float(best[14])

        if conf < 0.72:
            return {
                "ok": False,
                "hint": "正面をむいてね",
                "voice": "顔が少しはっきり見えなかったよ！正面を向いて、もう一度「とうろく」ボタンを押してね！",
                "best_face": best,
            }
        if bw < 44 or bh < 44:
            return {
                "ok": False,
                "hint": "もうすこし近づいてね",
                "voice": "ちょっと遠いみたい！もう少しカメラに近づいて、もう一度「とうろく」ボタンを押してね！",
                "best_face": best,
            }
        if x < -10 or y < -10 or (x + bw) > (iw + 10) or (y + bh) > (ih + 10):
            return {
                "ok": False,
                "hint": "まん中にうつしてね",
                "voice": "顔が画面の端で切れちゃってるよ！真ん中に映して、もう一度「とうろく」ボタンを押してね！",
                "best_face": best,
            }

        x0, y0 = max(0, x), max(0, y)
        x1, y1 = min(iw, x + bw), min(ih, y + bh)
        roi = img[y0:y1, x0:x1]
        if roi.size > 0:
            gray = cv2.cvtColor(roi, cv2.COLOR_BGR2GRAY)
            bright = float(gray.mean())
            if bright < 30.0:
                return {
                    "ok": False,
                    "hint": "明るい場所でうつして",
                    "voice": "ちょっと暗くて顔が見えにくいよ！もう少し明るいところで正面を見て、もう一度「とうろく」ボタンを押してね！",
                    "best_face": best,
                }
            lap_var = float(cv2.Laplacian(gray, cv2.CV_64F).var())
            if lap_var < 12.0:
                return {
                    "ok": False,
                    "hint": "うごかずピタッとね",
                    "voice": "少しブレちゃったみたい！一瞬だけ動かずに正面を見て、もう一度「とうろく」ボタンを押してね！",
                    "best_face": best,
                }

        return {
            "ok": True,
            "hint": "OK! とうろくしてね",
            "voice": "",
            "best_face": best,
        }

    def register_face(
        self,
        jpeg_bytes: bytes | None = None,
        name: str = USER_NAME,
        strict_quality: bool = False,
    ) -> dict:
        """JPEG 画像（省略時は最新カメラフレーム）から識別可能な品質の顔を登録する。"""
        with self._lock:
            raw = jpeg_bytes if jpeg_bytes is not None else self.latest_raw_jpeg
            if not raw:
                return {
                    "ok": False,
                    "retry": True,
                    "hint": "カメラじゅんび中...",
                    "error": "カメラの画像がまだ届いてないみたい！少し待ってからもう一度「とうろく」ボタンを押してね！",
                }

            img = self._decode_image(raw)
            if img is None:
                return {
                    "ok": False,
                    "retry": True,
                    "hint": "もういちどおしてね",
                    "error": "画像をうまく読み込めなかったよ！もう一度「とうろく」ボタンを押してね！",
                }

            faces = self._detect_faces(img)
            if strict_quality:
                q = self._evaluate_face_quality(img, faces)
                if not q["ok"]:
                    return {
                        "ok": False,
                        "retry": True,
                        "hint": q["hint"],
                        "error": q["voice"],
                    }
                best_face = q["best_face"]
            else:
                if faces is None or len(faces) == 0:
                    return {"ok": False, "retry": True, "hint": "顔をうつしてね", "error": "顔が見つかりませんでした。カメラ正面を見て試してください"}
                best_face = max(faces, key=lambda f: float(f[2] * f[3]))

            feat = self._extract_feature(img, best_face)
            if feat is None or float(np.linalg.norm(feat)) < 1e-4:
                return {
                    "ok": False,
                    "retry": True,
                    "hint": "もういちど正面をみて",
                    "error": "顔の特徴をうまく取れなかったよ！正面を向いて、もう一度「とうろく」ボタンを押してね！",
                }

            self._db.setdefault(name, []).append(feat)
            if len(self._db[name]) > 15:
                self._db[name] = self._db[name][-15:]
            self._save_db()
            count = len(self._db[name])
            self._present_map[name] = True
            self._last_seen_map[name] = time.time()
            log.info(f"Registered face for {name!r} (total templates: {count}, strict={strict_quality})")
            return {"ok": True, "name": name, "count": count}

    def process_frame(
        self,
        jpeg_bytes: bytes,
        vision_mode: str = "idle",
        vision_engine=None,
    ) -> dict:
        """
        カメラフレームをリアルタイム解析する。
        ・通常時: 高速 YuNet + SFace 顔認識 & 在席トラッキング
        ・ゲーム時 (vision_mode != "idle"): MediaPipe Hand/Face リアルタイム判定も同一パスで実行!
        """
        now = time.time()
        with self._lock:
            self.latest_raw_jpeg = jpeg_bytes
            self.latest_raw_ts = now
            if self._last_frame_ts > 0:
                dt = now - self._last_frame_ts
                if 0.02 <= dt <= 10.0:
                    inst_fps = 1.0 / dt
                    self._fps_ema = inst_fps if self._fps_ema <= 0 else (0.7 * self._fps_ema + 0.3 * inst_fps)
            self._last_frame_ts = now

            img = self._decode_image(jpeg_bytes)
            if img is None:
                return {"ok": False, "should_greet": False, "vision": None}

            annotated = img.copy()
            vision_res = None

            # ゲーム中のリアルタイム手/顔向き解析 (MediaPipe ~2..18ms/frame)
            if vision_mode != "idle" and vision_engine is not None:
                vision_res = vision_engine.analyze_game_frame(img, vision_mode, annotate_out=annotated)

            # 顔検出＆認識 (ゲーム高速ストリーミング中も 0.6秒ごと or 通常時は毎フレーム実行)
            run_face_id = (vision_mode == "idle") or ((now - float(self.latest_result.get("timestamp") or 0.0)) >= 0.6)
            detected_list = list(self.latest_result.get("faces") or []) if not run_face_id else []
            recognized_name = self.latest_result.get("recognized_name") if not run_face_id else None
            best_score = float(self.latest_result.get("best_score") or 0.0) if not run_face_id else 0.0
            should_greet = False
            greet_name = None
            last_seen_ago = None
            reg_q = {"ok": False, "hint": "顔を枠にうつしてね", "voice": ""}

            if run_face_id:
                faces = self._detect_faces(img)
                reg_q = self._evaluate_face_quality(img, faces)
                seen_names: set[str] = set()
                if faces is not None:
                    for row in faces:
                        x, y, bw, bh = [int(v) for v in row[:4]]
                        det_conf = float(row[14])
                        name, score = (None, 0.0)
                        if self._norm_cache:
                            feat = self._extract_feature(img, row)
                            name, score = self._match_feature(feat)
                        if score > best_score:
                            best_score = score
                        if name is not None:
                            recognized_name = name
                            seen_names.add(name)

                        detected_list.append({
                            "box": [x, y, bw, bh],
                            "det_conf": round(det_conf, 3),
                            "name": name or "unknown",
                            "score": round(score, 3),
                        })

                        color = (0, 235, 95) if name else (0, 185, 255)
                        cv2.rectangle(annotated, (x, y), (x + bw, y + bh), color, 2)
                        label = f"{name or '?'} {int(score * 100)}%" if self._norm_cache else f"FACE {int(det_conf * 100)}%"
                        cv2.putText(
                            annotated, label, (x, max(16, y - 6)),
                            cv2.FONT_HERSHEY_SIMPLEX, 0.48, color, 2, cv2.LINE_AA
                        )

                # 登録ユーザーごとの在席＆挨拶ステートマシン更新
                for uname in list(self._db.keys()):
                    if uname in seen_names:
                        self._hits_map[uname] = self._hits_map.get(uname, 0) + 1
                        prev_seen = self._last_seen_map.get(uname, 0.0)
                        self._last_seen_map[uname] = now
                        if not self._present_map.get(uname, False) and self._hits_map[uname] >= self.confirm_frames:
                            self._present_map[uname] = True
                            if (now - self._last_greet_map.get(uname, 0.0)) >= 15.0:
                                should_greet = True
                                greet_name = uname
                                self._last_greet_map[uname] = now
                                last_seen_ago = (now - prev_seen) if prev_seen > 0 else None
                                log.info(
                                    f"Face greeting triggered for {uname!r} "
                                    f"(score={best_score:.3f}, away={last_seen_ago})"
                                )
                    else:
                        self._hits_map[uname] = 0
                        last_ts = self._last_seen_map.get(uname, 0.0)
                        if self._present_map.get(uname, False) and last_ts > 0 and (now - last_ts) >= self.absence_sec:
                            self._present_map[uname] = False
                            self._ema_scores.pop(uname, None)
                            log.info(f"User {uname!r} marked ABSENT after {self.absence_sec:.0f}s")

            # 右下にリアルタイム FPS HUD を描画
            cv2.putText(
                annotated, f"{self._fps_ema:.1f} FPS",
                (annotated.shape[1] - 78, annotated.shape[0] - 8),
                cv2.FONT_HERSHEY_SIMPLEX, 0.45, (180, 240, 255), 1, cv2.LINE_AA
            )

            ok_enc, enc_buf = cv2.imencode(".jpg", annotated, [int(cv2.IMWRITE_JPEG_QUALITY), 78])
            if ok_enc:
                self.latest_annotated_jpeg = enc_buf.tobytes()

            present_any = any(self._present_map.values())
            result = {
                "ok": True,
                "faces": detected_list,
                "recognized_name": recognized_name,
                "greet_name": greet_name or recognized_name or USER_NAME,
                "best_score": round(best_score, 3),
                "present": present_any,
                "should_greet": should_greet,
                "last_seen_ago": last_seen_ago,
                "fps": round(self._fps_ema, 1),
                "vision": vision_res,
                "reg_quality": {"ok": bool(reg_q.get("ok")), "hint": str(reg_q.get("hint") or "")},
                "frame_w": int(img.shape[1]),
                "frame_h": int(img.shape[0]),
                "timestamp": now,
            }
            self.latest_result = result
            return result
