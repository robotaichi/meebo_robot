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


class FaceRecognizer:
    """OpenCV YuNet (顔検出) + SFace (128次元顔識別) + 在席/挨拶トラッカー。"""

    def __init__(self):
        _DATA_DIR.mkdir(parents=True, exist_ok=True)
        self._lock = threading.Lock()
        self.threshold = FACE_SIMILARITY_THRESHOLD
        self.absence_sec = FACE_ABSENCE_SEC
        self.confirm_frames = FACE_CONFIRM_FRAMES

        # OpenCV モデル読み込み
        self._detector = cv2.FaceDetectorYN.create(
            str(_YUNET_PATH), "", (320, 240), score_threshold=0.65, nms_threshold=0.3, top_k=10
        )
        self._recognizer = cv2.FaceRecognizerSF.create(str(_SFACE_PATH), "")

        # 登録済み顔特徴量: {name: [np.ndarray(1, 128, float32), ...]}
        self._db: dict[str, list[np.ndarray]] = {}
        self._load_db()

        # 最新カメラフレーム & 認識状態 (Web UI 表示用)
        self.latest_raw_jpeg: bytes | None = None
        self.latest_annotated_jpeg: bytes | None = None
        self.latest_result: dict = {
            "faces": [],
            "recognized_name": None,
            "best_score": 0.0,
            "present": False,
            "timestamp": 0.0,
        }

        # 在席ステートマシン (おかえり挨拶用)
        self._present: bool = False
        self._consecutive_hits: int = 0
        self._last_seen_ts: float = 0.0
        self._last_greet_ts: float = 0.0

    def _load_db(self):
        if not _FACES_FILE.exists():
            self._db = {}
            return
        try:
            data = json.loads(_FACES_FILE.read_text(encoding="utf-8"))
            loaded = {}
            for name, vecs in data.items():
                loaded[name] = [np.array(v, dtype=np.float32).reshape(1, -1) for v in vecs]
            self._db = loaded
            total = sum(len(v) for v in self._db.values())
            log.info(f"Loaded {total} face template(s) for {list(self._db.keys())}")
        except Exception as e:
            log.error(f"Failed to load faces.json: {e}")
            self._db = {}

    def _save_db(self):
        serializable = {
            name: [v.flatten().tolist() for v in vecs]
            for name, vecs in self._db.items()
        }
        _FACES_FILE.write_text(
            json.dumps(serializable, ensure_ascii=False, indent=2),
            encoding="utf-8",
        )

    def list_registered(self) -> dict[str, int]:
        with self._lock:
            return {name: len(vecs) for name, vecs in self._db.items()}

    def clear_registered(self, name: str | None = None):
        with self._lock:
            if name:
                self._db.pop(name, None)
            else:
                self._db.clear()
            self._save_db()
            self._present = False
            self._consecutive_hits = 0

    def reset_presence(self):
        """不在状態へリセット（次回の顔認識で即おかえり挨拶が発動する）。"""
        with self._lock:
            self._present = False
            self._consecutive_hits = 0
            self._last_greet_ts = 0.0
            log.info("Presence reset to ABSENT (ready to greet on next detection)")

    def _decode_image(self, jpeg_bytes: bytes) -> np.ndarray | None:
        arr = np.frombuffer(jpeg_bytes, dtype=np.uint8)
        img = cv2.imdecode(arr, cv2.IMREAD_COLOR)
        return img

    def _detect_faces(self, img: np.ndarray) -> np.ndarray | None:
        h, w = img.shape[:2]
        self._detector.setInputSize((w, h))
        _, faces = self._detector.detect(img)
        if faces is not None and len(faces) > 0:
            return faces

        # 暗い環境向けフォールバック: 輝度・コントラスト強調 (CLAHE) で再検出
        lab = cv2.cvtColor(img, cv2.COLOR_BGR2LAB)
        l_ch, a_ch, b_ch = cv2.split(lab)
        clahe = cv2.createCLAHE(clipLimit=2.5, tileGridSize=(8, 8))
        enhanced = cv2.cvtColor(cv2.merge((clahe.apply(l_ch), a_ch, b_ch)), cv2.COLOR_LAB2BGR)
        _, faces = self._detector.detect(enhanced)
        if faces is not None and len(faces) > 0:
            return faces
        return None

    def _extract_feature(self, img: np.ndarray, face_row: np.ndarray) -> np.ndarray:
        aligned = self._recognizer.alignCrop(img, face_row)
        feat = self._recognizer.feature(aligned)
        return feat.copy()

    def _match_feature(self, feat: np.ndarray) -> tuple[str | None, float]:
        best_name = None
        best_score = 0.0
        for name, templates in self._db.items():
            for tmpl in templates:
                score = float(self._recognizer.match(feat, tmpl, cv2.FaceRecognizerSF_FR_COSINE))
                if score > best_score:
                    best_score = score
                    best_name = name
        if best_score >= self.threshold:
            return best_name, best_score
        return None, best_score

    def register_face(self, jpeg_bytes: bytes | None = None, name: str = USER_NAME) -> dict:
        """JPEG 画像（省略時は最新カメラフレーム）から最も大きい顔を登録する。"""
        with self._lock:
            raw = jpeg_bytes if jpeg_bytes is not None else self.latest_raw_jpeg
            if not raw:
                return {"ok": False, "error": "カメラ画像がまだ届いていません"}

            img = self._decode_image(raw)
            if img is None:
                return {"ok": False, "error": "画像のデコードに失敗しました"}

            faces = self._detect_faces(img)
            if faces is None or len(faces) == 0:
                return {"ok": False, "error": "顔が見つかりませんでした。カメラ正面を見て試してください"}

            # 最も面積の大きい顔を選択
            best_face = max(faces, key=lambda f: float(f[2] * f[3]))
            feat = self._extract_feature(img, best_face)
            self._db.setdefault(name, []).append(feat)
            # 最大 15 テンプレートに制限（古いものから落とす）
            if len(self._db[name]) > 15:
                self._db[name] = self._db[name][-15:]
            self._save_db()
            count = len(self._db[name])
            # 登録直後に誤って「おかえり」しないよう現在在席扱いにする
            self._present = True
            self._last_seen_ts = time.time()
            log.info(f"Registered face for {name!r} (total templates: {count})")
            return {"ok": True, "name": name, "count": count}

    def process_frame(self, jpeg_bytes: bytes) -> dict:
        """カメラフレームを解析し、認識結果と挨拶すべきか (should_greet) を返す。"""
        now = time.time()
        with self._lock:
            self.latest_raw_jpeg = jpeg_bytes
            img = self._decode_image(jpeg_bytes)
            if img is None:
                return {"ok": False, "should_greet": False}

            annotated = img.copy()
            faces = self._detect_faces(img)
            detected_list = []
            recognized_name = None
            best_score = 0.0

            if faces is not None:
                for row in faces:
                    x, y, bw, bh = [int(v) for v in row[:4]]
                    det_conf = float(row[14])
                    feat = self._extract_feature(img, row)
                    name, score = self._match_feature(feat)
                    if score > best_score:
                        best_score = score
                    if name is not None:
                        recognized_name = name

                    detected_list.append({
                        "box": [x, y, bw, bh],
                        "det_conf": round(det_conf, 3),
                        "name": name or "unknown",
                        "score": round(score, 3),
                    })

                    color = (0, 230, 80) if name else (0, 180, 255)
                    cv2.rectangle(annotated, (x, y), (x + bw, y + bh), color, 2)
                    label = f"{'OK' if name else '?'} {score:.2f}"
                    cv2.putText(
                        annotated, label, (x, max(16, y - 6)),
                        cv2.FONT_HERSHEY_SIMPLEX, 0.5, color, 2, cv2.LINE_AA
                    )

            # 在席＆挨拶ステートマシン更新
            should_greet = False
            last_seen_ago = None

            if recognized_name == USER_NAME:
                self._consecutive_hits += 1
                prev_seen = self._last_seen_ts
                self._last_seen_ts = now
                if not self._present and self._consecutive_hits >= self.confirm_frames:
                    # 不在 → 在席へ遷移！
                    self._present = True
                    # 連続挨拶防止の最小クールダウン (15秒)
                    if now - self._last_greet_ts >= 15.0:
                        should_greet = True
                        self._last_greet_ts = now
                        last_seen_ago = (now - prev_seen) if prev_seen > 0 else None
                        log.info(
                            f"Face greeting triggered for {USER_NAME!r} "
                            f"(score={best_score:.3f}, away={last_seen_ago})"
                        )
            else:
                self._consecutive_hits = 0
                if self._present and self._last_seen_ts > 0 and (now - self._last_seen_ts) >= self.absence_sec:
                    self._present = False
                    log.info(f"User {USER_NAME!r} marked ABSENT after {self.absence_sec:.0f}s")

            # アノテーション済み画像を JPEG 保存 (Web UI プレビュー用)
            ok_enc, enc_buf = cv2.imencode(".jpg", annotated, [int(cv2.IMWRITE_JPEG_QUALITY), 80])
            if ok_enc:
                self.latest_annotated_jpeg = enc_buf.tobytes()

            result = {
                "ok": True,
                "faces": detected_list,
                "recognized_name": recognized_name,
                "best_score": round(best_score, 3),
                "present": self._present,
                "should_greet": should_greet,
                "last_seen_ago": last_seen_ago,
                "timestamp": now,
            }
            self.latest_result = result
            return result
