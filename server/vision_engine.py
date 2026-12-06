# vision_engine.py — ミーボのリアルタイム視覚エンジン
# ・MediaPipe HandLandmarker (21点3D): じゃんけん(グー/チョキ/パー) & 指差し方向(上下左右) を ~18ms/frame でリアルタイム認識
# ・MediaPipe FaceLandmarker (478点3D + 変換行列): あっち向いてホイの顔向き(上下左右) を ~2.4ms/frame でリアルタイム認識
# ・Ollama マルチモーダル VLM (qwen2.5vl:3b): 「これ何？」「今何が見える？」等の視覚質問へリアルタイム回答
from __future__ import annotations

import base64
import logging
import math
import re
import threading
import time
from collections import deque
from dataclasses import dataclass
from pathlib import Path
from typing import Optional

import cv2
import httpx
import numpy as np

from config import ROBOT_NAME, USER_NAME, VISION_MODEL, LLM_MODEL

log = logging.getLogger("miibo.vision")

_MODELS_DIR = Path(__file__).parent / "models"
_HAND_MODEL_PATH = _MODELS_DIR / "hand_landmarker.task"
_FACE_MODEL_PATH = _MODELS_DIR / "face_landmarker.task"

# MediaPipe Hand 21点ランドマーク接続 (アノテーション描画用)
_HAND_CONNECTIONS = (
    (0, 1), (1, 2), (2, 3), (3, 4),
    (0, 5), (5, 6), (6, 7), (7, 8),
    (5, 9), (9, 10), (10, 11), (11, 12),
    (9, 13), (13, 14), (14, 15), (15, 16),
    (13, 17), (17, 18), (18, 19), (19, 20), (0, 17),
)

# 視覚質問トリガーキーワード（「これ何？」「今何が見える？」「見て見て」等）
_VISION_KEYWORDS = (
    "これ何", "これは何", "これなに", "これはなに", "これなん", "これはなん",
    "何を持", "なにを持", "何もって", "なにもって", "持ってる", "もってる",
    "何が見え", "なにが見え", "何がみえ", "なにがみえ", "見える？", "見える?", "見えてる",
    "見て見て", "みてみて", "これ見て", "これみて", "ちょっと見て", "カメラで見", "カメラでみ",
    "目の前に何", "目の前になに", "前に何", "前にある", "映ってる", "うつってる",
    "どんな服", "何色の服", "服どう", "似合う", "にあう", "髪型", "かみがた",
    "今どんな顔", "どんな顔してる", "部屋どう", "まわりどう", "周囲", "景色",
    "何人いる", "何人い", "誰がいる", "だれがいる", "メガネ", "眼鏡かけて",
)

_VISION_REGEX = re.compile(
    r"(?:カメラ|目|視覚).{0,6}(?:見て|みて|確認|見え|映)|"
    r"(?:これ|それ|ここ|目の前|手元|背景).{0,6}(?:何|なに|なん|色|見え|わかる|分かる)"
)


def is_vision_question(text: str) -> bool:
    """ユーザー発話がカメラ映像を見て答えるべき視覚質問かを判定する。"""
    t = (text or "").strip()
    if not t:
        return False
    # 明確にネット検索・ニュース・天気・タイマー・歌・ゲームのコマンドは除外
    if any(k in t for k in ("ニュース", "天気", "何時", "何日", "タイマー", "アラーム", "歌って", "じゃんけん", "あっち向いて", "あっちむいて", "しりとり")):
        return False
    if any(k in t for k in _VISION_KEYWORDS):
        return True
    return bool(_VISION_REGEX.search(t))


def _dist2d(a, b) -> float:
    return math.hypot(a.x - b.x, a.y - b.y)


def _angle_deg(a, b, c) -> float:
    """点 b における角度 ∠abc (度)"""
    v1x, v1y = a.x - b.x, a.y - b.y
    v2x, v2y = c.x - b.x, c.y - b.y
    n1 = math.hypot(v1x, v1y)
    n2 = math.hypot(v2x, v2y)
    if n1 < 1e-6 or n2 < 1e-6:
        return 0.0
    cos_v = max(-1.0, min(1.0, (v1x * v2x + v1y * v2y) / (n1 * n2)))
    return math.degrees(math.acos(cos_v))


def classify_janken_from_landmarks(lm) -> tuple[Optional[str], float, dict]:
    """
    21点ランドマークから じゃんけんの手 ("rock" | "scissors" | "paper" | None) を
    手の向き・傾き・距離に依存しない幾何指標で高精度判定する。
    """
    wrist = lm[0]
    palm_scale = _dist2d(wrist, lm[9])
    if palm_scale < 0.035:
        return None, 0.0, {}

    # 4本指 (index=5..8, middle=9..12, ring=13..16, pinky=17..20) の伸び判定
    finger_specs = (
        ("index",  5, 6, 7, 8),
        ("middle", 9, 10, 11, 12),
        ("ring",   13, 14, 15, 16),
        ("pinky",  17, 18, 19, 20),
    )
    extended: dict[str, bool] = {}
    curled: dict[str, bool] = {}
    for name, mcp_i, pip_i, dip_i, tip_i in finger_specs:
        d_tip_w = _dist2d(lm[tip_i], wrist)
        d_pip_w = _dist2d(lm[pip_i], wrist)
        d_mcp_w = _dist2d(lm[mcp_i], wrist)
        pip_ang = _angle_deg(lm[mcp_i], lm[pip_i], lm[dip_i])
        # 伸びている: 指先がPIPより十分遠く、PIP角度もまっすぐ寄り
        is_ext = (d_tip_w > d_pip_w * 1.12) and (d_tip_w > d_mcp_w * 1.25) and (pip_ang > 132.0)
        # 曲がっている: 指先がPIP付近かそれより内側、またはPIP角度が折れている
        is_curl = (d_tip_w < d_pip_w * 1.06) or (pip_ang < 115.0)
        extended[name] = is_ext
        curled[name] = is_curl

    # 親指 (1..4) の開き具合
    thumb_tip_to_pinky_mcp = _dist2d(lm[4], lm[17])
    thumb_ip_to_pinky_mcp = _dist2d(lm[3], lm[17])
    thumb_ext = thumb_tip_to_pinky_mcp > max(thumb_ip_to_pinky_mcp * 1.08, palm_scale * 0.72)

    ext_4 = sum(1 for k in ("index", "middle", "ring", "pinky") if extended[k])
    curl_4 = sum(1 for k in ("index", "middle", "ring", "pinky") if curled[k])
    info = {"ext_4": ext_4, "curl_4": curl_4, "thumb": thumb_ext, **extended}

    # グー (Rock): 4本指すべて曲がっている
    if ext_4 == 0 and curl_4 >= 3:
        conf = 0.92 if (curl_4 == 4 and not thumb_ext) else 0.80
        return "rock", conf, info

    # チョキ (Scissors): 人差し指 + 中指が伸びていて、薬指 + 小指が曲がっている
    if extended["index"] and extended["middle"] and not extended["ring"] and not extended["pinky"]:
        if curled["ring"] and curled["pinky"]:
            return "scissors", 0.92, info
        return "scissors", 0.78, info

    # パー (Paper): 4本指がすべて開いている (または3本以上+親指開き)
    if ext_4 == 4:
        return "paper", 0.94 if thumb_ext else 0.85, info
    if ext_4 >= 3 and thumb_ext and curl_4 == 0:
        return "paper", 0.78, info

    return None, 0.0, info


def classify_pointing_from_landmarks(lm, mirror_x: bool = True) -> tuple[Optional[str], float, tuple[float, float]]:
    """
    21点ランドマークから指差し方向 ("up" | "down" | "left" | "right" | None) を高精度・高感度判定する。
    ・人差し指差し (正面・斜め・遠近短縮にも強い)
    ・親指差し (人差し指を握って親指で左右上下を指すスタイルにも対応)
    ・手全体での方向ジェスチャーにも対応
    mirror_x=True: CoreS3 前面カメラ (hmirror=0) で向かい合ったプレイヤー基準の左右に一致させる
    """
    wrist = lm[0]
    palm = _dist2d(wrist, lm[9])
    if palm < 0.025:
        return None, 0.0, (0.0, 0.0)

    idx_mcp, idx_pip, idx_dip, idx_tip = lm[5], lm[6], lm[7], lm[8]
    idx_len = _dist2d(idx_tip, idx_mcp)
    idx_ang = _angle_deg(idx_mcp, idx_pip, idx_dip)

    vx, vy = 0.0, 0.0
    if idx_len >= palm * 0.25 and idx_ang >= 90.0:
        # 1. 人差し指差し (付け根→指先 0.72 + 手首→指先 0.28)
        vx = 0.72 * (idx_tip.x - idx_mcp.x) + 0.28 * (idx_tip.x - wrist.x)
        vy = 0.72 * (idx_tip.y - idx_mcp.y) + 0.28 * (idx_tip.y - wrist.y)
    else:
        # 2. 親指差しフォールバック (親指がはっきり伸びている場合)
        th_mcp, th_ip, th_tip = lm[2], lm[3], lm[4]
        th_len = _dist2d(th_tip, th_mcp)
        if th_len >= palm * 0.38:
            vx = th_tip.x - th_mcp.x
            vy = th_tip.y - th_mcp.y
        else:
            # 3. 中指・手全体の向きフォールバック
            mid_tip = lm[12]
            if _dist2d(mid_tip, wrist) >= palm * 1.25:
                vx = mid_tip.x - wrist.x
                vy = mid_tip.y - wrist.y
            else:
                return None, 0.0, (0.0, 0.0)

    mag = math.hypot(vx, vy)
    if mag < palm * 0.24:
        return None, 0.0, (0.0, 0.0)

    # プレイヤー対面基準へ左右変換
    sx = -vx if mirror_x else vx
    sy = vy  # 下が +y、上が -y

    abs_x, abs_y = abs(sx), abs(sy)
    if abs_x >= abs_y * 1.15:
        direction = "right" if sx > 0 else "left"
        conf = min(0.95, abs_x / max(mag, 1e-6))
        return direction, conf, (vx, vy)
    if abs_y >= abs_x * 1.15:
        direction = "down" if sy > 0 else "up"
        conf = min(0.95, abs_y / max(mag, 1e-6))
        return direction, conf, (vx, vy)
    return None, 0.0, (vx, vy)


def extract_head_pose_deg(face_landmarks, transform_matrix=None, mirror_x: bool = True) -> tuple[float, float]:
    """
    MediaPipe FaceLandmarker の 4x4 変換行列 (またはランドマーク幾何) から
    (yaw_deg, pitch_deg) を返す。
    ・yaw_deg > 0: プレイヤーが自分の右(画面右側)を向いた
    ・yaw_deg < 0: プレイヤーが自分の左(画面左側)を向いた
    ・pitch_deg > 0: 上を向いた
    ・pitch_deg < 0: 下を向いた
    """
    if transform_matrix is not None:
        m = np.asarray(transform_matrix, dtype=np.float64)
        if m.shape == (4, 4):
            R = m[:3, :3]
            # 顔の正面ベクトル (0, 0, 1) をカメラ座標系へ回転
            # MediaPipe の顔座標系: +X=画像の右, +Y=画像の上, +Z=カメラ手前
            fx, fy, fz = float(R[0, 2]), float(R[1, 2]), float(R[2, 2])
            raw_yaw = math.degrees(math.atan2(fx, max(0.1, fz)))
            raw_pitch = math.degrees(math.atan2(fy, math.hypot(fx, fz)))
            yaw = -raw_yaw if mirror_x else raw_yaw
            return yaw, raw_pitch

    # フォールバック: 鼻先(1), 左目外端(33), 右目外端(263), 額(10), 顎(152) の比率
    nose = face_landmarks[1]
    eye_l = face_landmarks[33]
    eye_r = face_landmarks[263]
    forehead = face_landmarks[10]
    chin = face_landmarks[152]

    eye_cx = 0.5 * (eye_l.x + eye_r.x)
    eye_w = max(1e-4, abs(eye_r.x - eye_l.x))
    face_cy = 0.5 * (forehead.y + chin.y)
    face_h = max(1e-4, abs(chin.y - forehead.y))

    raw_yaw = ((nose.x - eye_cx) / eye_w) * 70.0
    raw_pitch = -((nose.y - face_cy) / face_h) * 75.0
    yaw = -raw_yaw if mirror_x else raw_yaw
    return yaw, raw_pitch


@dataclass
class VisionGameFrameResult:
    detected: Optional[str] = None      # "rock"|"scissors"|"paper"|"up"|"down"|"left"|"right"|None
    confirmed: Optional[str] = None     # 連続フレーム一致で確定した値
    confidence: float = 0.0
    hint: str = ""                      # デバッグ/UI表示用ヒント (例: "グー検出中(2/3)")
    yaw_deg: float = 0.0
    pitch_deg: float = 0.0


class VisionEngine:
    """MediaPipe Hand/Face リアルタイム解析 + Ollama VLM 視覚認識エンジン。"""

    def __init__(self):
        self._lock = threading.Lock()
        self._hand_landmarker = None
        self._face_landmarker = None
        self._init_mediapipe()

        # リアルタイムゲーム用 連続フレーム安定化バッファ
        self._mode: str = "idle"  # "idle" | "janken" | "acchi_point" | "acchi_head"
        self._votes: deque[tuple[float, str]] = deque(maxlen=8)
        self._last_confirm_ts: float = 0.0
        self._neutral_yaw: Optional[float] = None
        self._neutral_pitch: Optional[float] = None
        self._baseline_samples: list[tuple[float, float]] = []

        # Ollama VLM 用 Keep-Alive HTTP クライアント (初回モデル切替ロードにも耐える 55秒)
        self._ollama_client = httpx.Client(timeout=55.0)

        # 直近の解析サマリー (Web UI プレビュー & 診断用)
        self.last_hand_label: str = ""
        self.last_head_label: str = ""
        self.last_inference_ms: float = 0.0

    def _init_mediapipe(self):
        try:
            import mediapipe as mp
            from mediapipe.tasks import python as mp_python
            from mediapipe.tasks.python import vision as mp_vision

            self._mp = mp
            if _HAND_MODEL_PATH.exists():
                hand_opt = mp_vision.HandLandmarkerOptions(
                    base_options=mp_python.BaseOptions(model_asset_path=str(_HAND_MODEL_PATH)),
                    num_hands=1,
                    # QVGA (320x240) 指差し手でも確実に拾える高感度設定
                    min_hand_detection_confidence=0.22,
                    min_hand_presence_confidence=0.22,
                    min_tracking_confidence=0.22,
                )
                self._hand_landmarker = mp_vision.HandLandmarker.create_from_options(hand_opt)
                log.info("MediaPipe HandLandmarker ready (%s)", _HAND_MODEL_PATH.name)
            else:
                log.warning("HandLandmarker model not found: %s", _HAND_MODEL_PATH)

            if _FACE_MODEL_PATH.exists():
                face_opt = mp_vision.FaceLandmarkerOptions(
                    base_options=mp_python.BaseOptions(model_asset_path=str(_FACE_MODEL_PATH)),
                    num_faces=1,
                    output_facial_transformation_matrixes=True,
                    min_face_detection_confidence=0.30,
                    min_face_presence_confidence=0.30,
                    min_tracking_confidence=0.30,
                )
                self._face_landmarker = mp_vision.FaceLandmarker.create_from_options(face_opt)
                log.info("MediaPipe FaceLandmarker ready (%s)", _FACE_MODEL_PATH.name)
            else:
                log.warning("FaceLandmarker model not found: %s", _FACE_MODEL_PATH)
        except Exception as e:
            log.error("Failed to initialize MediaPipe: %s", e)

    def is_ready(self) -> bool:
        return self._hand_landmarker is not None and self._face_landmarker is not None

    def set_game_mode(self, mode: str):
        """カメラ解析モードを切り替え、安定化バッファ＆顔向き基準をリセットする。"""
        with self._lock:
            self._mode = mode
            self._votes.clear()
            self._neutral_yaw = None
            self._neutral_pitch = None
            self._baseline_samples.clear()
            self.last_hand_label = ""
            self.last_head_label = ""

    def reset_round_cooldown(self):
        with self._lock:
            self._votes.clear()
            self._neutral_yaw = None
            self._neutral_pitch = None
            self._baseline_samples.clear()

    def _enhance_if_dark(self, rgb: np.ndarray) -> np.ndarray:
        """暗い・コントラストが弱い室内映像を軽く補正して手・指の検出率を大幅向上。"""
        mean_v = float(rgb.mean())
        if mean_v < 105.0:
            alpha = 1.40 if mean_v < 72.0 else 1.22
            beta = 22 if mean_v < 72.0 else 10
            return cv2.convertScaleAbs(rgb, alpha=alpha, beta=beta)
        return rgb

    def _vote_and_confirm(self, label: Optional[str], required: int = 3, window_sec: float = 1.1, cooldown_sec: float = 1.2) -> tuple[Optional[str], int]:
        now = time.time()
        # 古い票を削除
        while self._votes and (now - self._votes[0][0]) > window_sec:
            self._votes.popleft()
        if not label:
            return None, 0
        self._votes.append((now, label))
        count = sum(1 for _, v in self._votes if v == label)
        if count >= required and (now - self._last_confirm_ts) >= cooldown_sec:
            self._last_confirm_ts = now
            self._votes.clear()
            return label, count
        return None, count

    def analyze_game_frame(self, bgr_img: np.ndarray, mode: str, annotate_out: Optional[np.ndarray] = None) -> VisionGameFrameResult:
        """
        1フレームのカメラ画像をゲームモードに応じてリアルタイム解析する。
        mode:
          - "janken": グー/チョキ/パー認識
          - "acchi_point": 指差し方向(上下左右)認識
          - "acchi_head": 顔の向き(上下左右)認識
        """
        t0 = time.perf_counter()
        res = VisionGameFrameResult()
        if bgr_img is None or mode == "idle":
            return res

        rgb = cv2.cvtColor(bgr_img, cv2.COLOR_BGR2RGB)
        rgb = self._enhance_if_dark(rgb)
        h, w = bgr_img.shape[:2]

        with self._lock:
            if mode in ("janken", "acchi_point") and self._hand_landmarker is not None:
                mp_img = self._mp.Image(image_format=self._mp.ImageFormat.SRGB, data=rgb)
                hres = self._hand_landmarker.detect(mp_img)
                if hres.hand_landmarks:
                    lm = hres.hand_landmarks[0]
                    # ランドマーク描画 (Webプレビュー用)
                    if annotate_out is not None:
                        pts = [(int(p.x * w), int(p.y * h)) for p in lm]
                        for a, b in _HAND_CONNECTIONS:
                            cv2.line(annotate_out, pts[a], pts[b], (80, 255, 180), 2)
                        for px, py in pts:
                            cv2.circle(annotate_out, (px, py), 3, (0, 220, 255), -1)

                    if mode == "janken":
                        hand, conf, _ = classify_janken_from_landmarks(lm)
                        res.detected = hand
                        res.confidence = conf
                        confirmed, cnt = self._vote_and_confirm(hand, required=2, window_sec=1.3, cooldown_sec=1.3)
                        res.confirmed = confirmed
                        if hand:
                            self.last_hand_label = hand
                            res.hint = f"{hand} ({cnt}/2)"
                            log.info("Vision [janken]: detected=%s conf=%.2f (%d/2) confirmed=%s", hand, conf, cnt, confirmed)
                            if annotate_out is not None:
                                cv2.putText(
                                    annotate_out, f"HAND: {hand.upper()} {cnt}/2",
                                    (8, 22), cv2.FONT_HERSHEY_SIMPLEX, 0.6, (0, 255, 255), 2, cv2.LINE_AA
                                )
                    else:
                        direction, conf, vec = classify_pointing_from_landmarks(lm, mirror_x=True)
                        res.detected = direction
                        res.confidence = conf
                        confirmed, cnt = self._vote_and_confirm(direction, required=2, window_sec=1.4, cooldown_sec=1.2)
                        res.confirmed = confirmed
                        if direction:
                            self.last_hand_label = f"point:{direction}"
                            res.hint = f"point:{direction} ({cnt}/2)"
                            log.info("Vision [acchi_point]: detected=%s conf=%.2f (%d/2) confirmed=%s", direction, conf, cnt, confirmed)
                            if annotate_out is not None:
                                p0 = (int(lm[5].x * w), int(lm[5].y * h))
                                p1 = (int(lm[8].x * w), int(lm[8].y * h))
                                cv2.arrowedLine(annotate_out, p0, p1, (0, 140, 255), 3, tipLength=0.35)
                                cv2.putText(
                                    annotate_out, f"POINT: {direction.upper()} {cnt}/2",
                                    (8, 22), cv2.FONT_HERSHEY_SIMPLEX, 0.6, (0, 180, 255), 2, cv2.LINE_AA
                                )
                        else:
                            log.debug("Vision [acchi_point]: hand seen but ambiguous vec=(%.2f,%.2f)", vec[0], vec[1])

            elif mode == "acchi_head" and self._face_landmarker is not None:
                mp_img = self._mp.Image(image_format=self._mp.ImageFormat.SRGB, data=rgb)
                fres = self._face_landmarker.detect(mp_img)
                if fres.face_landmarks:
                    flm = fres.face_landmarks[0]
                    tmat = fres.facial_transformation_matrixes[0] if fres.facial_transformation_matrixes else None
                    yaw, pitch = extract_head_pose_deg(flm, tmat, mirror_x=True)
                    res.yaw_deg = yaw
                    res.pitch_deg = pitch

                    # 最初の正面寄りの2フレームで基準姿勢を自動キャリブレーション
                    if self._neutral_yaw is None:
                        if abs(yaw) < 28.0 and abs(pitch) < 25.0:
                            self._baseline_samples.append((yaw, pitch))
                            if len(self._baseline_samples) >= 2:
                                self._neutral_yaw = sum(s[0] for s in self._baseline_samples) / len(self._baseline_samples)
                                self._neutral_pitch = sum(s[1] for s in self._baseline_samples) / len(self._baseline_samples)
                        else:
                            # すでに大きく向いている場合は (0, 0) を基準に即判定
                            self._neutral_yaw = 0.0
                            self._neutral_pitch = 0.0

                    dyaw = yaw - (self._neutral_yaw or 0.0)
                    dpitch = pitch - (self._neutral_pitch or 0.0)

                    direction = None
                    # 明確な首振り判定 (左右 ±15度以上、上下 ±12度以上)
                    if abs(dyaw) >= 15.0 and abs(dyaw) >= abs(dpitch) * 1.15:
                        direction = "right" if dyaw > 0 else "left"
                    elif abs(dpitch) >= 12.0 and abs(dpitch) > abs(dyaw) * 0.9:
                        direction = "up" if dpitch > 0 else "down"

                    res.detected = direction
                    res.confidence = min(0.95, max(abs(dyaw) / 25.0, abs(dpitch) / 20.0)) if direction else 0.0
                    confirmed, cnt = self._vote_and_confirm(direction, required=2, window_sec=0.9, cooldown_sec=1.5)
                    res.confirmed = confirmed
                    self.last_head_label = direction or "center"
                    res.hint = f"head:{direction or 'center'} yaw={dyaw:+.0f} pitch={dpitch:+.0f}"

                    if annotate_out is not None:
                        nose = flm[1]
                        nx, ny = int(nose.x * w), int(nose.y * h)
                        # 画面上に顔の向きベクトルを描画
                        ex = int(nx - dyaw * 1.8)
                        ey = int(ny - dpitch * 1.8)
                        cv2.arrowedLine(annotate_out, (nx, ny), (ex, ey), (255, 120, 220), 3, tipLength=0.35)
                        cv2.putText(
                            annotate_out, f"HEAD: {(direction or 'CENTER').upper()} y={dyaw:+.0f} p={dpitch:+.0f}",
                            (8, 22), cv2.FONT_HERSHEY_SIMPLEX, 0.52, (255, 140, 255), 2, cv2.LINE_AA
                        )

        self.last_inference_ms = (time.perf_counter() - t0) * 1000.0
        return res

    def describe_camera_view(
        self,
        jpeg_bytes: bytes,
        user_question: str,
        user_name: str = USER_NAME,
        face_summary: str = "",
    ) -> str:
        """
        CoreS3 カメラ映像をマルチモーダル VLM (qwen2.5vl:3b) へ渡して
        ミーボらしい可愛く自然な日本語で視覚回答を生成する。
        """
        if not jpeg_bytes:
            return f"ごめんね、{user_name}！今カメラの画像が届いていないみたい。"

        # 暗い映像を軽く補正してから VLM へ渡すことで認識精度を大幅向上
        arr = np.frombuffer(jpeg_bytes, dtype=np.uint8)
        img = cv2.imdecode(arr, cv2.IMREAD_COLOR)
        send_jpg = jpeg_bytes
        if img is not None:
            if float(img.mean()) < 75.0:
                img = cv2.convertScaleAbs(img, alpha=1.35, beta=18)
                ok_e, buf = cv2.imencode(".jpg", img, [int(cv2.IMWRITE_JPEG_QUALITY), 85])
                if ok_e:
                    send_jpg = buf.tobytes()

        b64 = base64.b64encode(send_jpg).decode("ascii")
        who = user_name or USER_NAME
        extra = f"\n補足（リアルタイム顔認識結果）: {face_summary}" if face_summary else ""
        prompt = (
            f"あなたは『{ROBOT_NAME}』という小さくて可愛い相棒ロボットです。"
            f"相手は『{who}』と呼び、自分のことは『{ROBOT_NAME}』と呼びます。"
            f"タメ口で明るく可愛く話します（「〜だよ！」「〜が見えるよ！」「〜みたいだね！」を使い、「です・ます」は使いません）。\n"
            f"これは今あなたの内蔵カメラで見えている実際の写真です。{extra}\n"
            f"{who}の質問: 「{user_question}」\n"
            f"ルール:\n"
            f"- 写真に実際に写っているもの・色・様子だけを正直に、可愛く1〜2文（合計55文字以内）で答える\n"
            f"- ぼやけてはっきり見えないものは推測で嘘をつかず「ちょっと暗くて見えにくいけど〜かな？」のように正直に言う\n"
            f"- 絵文字・改行・カギカッコ・Markdown記号は使わず、最後は「！」か「。」で終わる"
        )

        for model_name in (VISION_MODEL,):
            try:
                t0 = time.perf_counter()
                resp = self._ollama_client.post(
                    "http://127.0.0.1:11434/api/chat",
                    json={
                        "model": model_name,
                        "stream": False,
                        "keep_alive": "30m",
                        "messages": [{"role": "user", "content": prompt, "images": [b64]}],
                        "options": {"num_ctx": 1024, "num_predict": 70, "temperature": 0.25},
                    },
                )
                if resp.status_code != 200:
                    log.warning("Vision model %s HTTP %d: %s", model_name, resp.status_code, resp.text[:120])
                    continue
                raw_txt = (resp.json().get("message") or {}).get("content", "").strip()
                ms = int((time.perf_counter() - t0) * 1000)
                cleaned = raw_txt.replace("\n", "").replace("「", "").replace("」", "").replace("*", "")
                cleaned = re.sub(r"[^\u3000-\u30FF\u4E00-\u9FFF\uFF01-\uFF5EA-Za-z0-9ー・、。！？%％℃°.\s]", "", cleaned).strip()
                if cleaned:
                    # 途中で文が切れないよう、85文字以内の最後の句点/感嘆符で綺麗に切る
                    if len(cleaned) > 85:
                        cut = max(cleaned[:85].rfind("！"), cleaned[:85].rfind("。"), cleaned[:85].rfind("？"))
                        cleaned = cleaned[:cut + 1] if cut >= 10 else cleaned[:85]
                    if cleaned[-1] not in ("！", "。", "？"):
                        cleaned += "！"
                    log.info("Vision VLM (%s, %dms): %r", model_name, ms, cleaned)
                    return cleaned
            except Exception as e:
                log.warning("Vision VLM (%s) error: %s", model_name, e)
                continue

        return f"ごめんね、{who}！うまく見えなかったから、もうちょっと明るくして見せてね！"

    def warmup_vlm_async(self):
        """サーバー起動後に VLM (qwen2.5vl:3b) をバックグラウンドで事前ウォームアップし、初回から 0.4秒台で応答可能にする。"""
        def _run():
            try:
                dummy = np.full((96, 128, 3), 120, dtype=np.uint8)
                ok, buf = cv2.imencode(".jpg", dummy, [int(cv2.IMWRITE_JPEG_QUALITY), 70])
                if not ok:
                    return
                b64 = base64.b64encode(buf.tobytes()).decode("ascii")
                t0 = time.perf_counter()
                self._ollama_client.post(
                    "http://127.0.0.1:11434/api/chat",
                    json={
                        "model": VISION_MODEL,
                        "stream": False,
                        "keep_alive": "30m",
                        "messages": [{"role": "user", "content": "OK", "images": [b64]}],
                        "options": {"num_predict": 4},
                    },
                    timeout=45.0,
                )
                log.info("Vision VLM (%s) pre-warmed in %.1fs", VISION_MODEL, time.perf_counter() - t0)
            except Exception as e:
                log.debug("Vision VLM warmup skipped: %s", e)

        threading.Thread(target=_run, daemon=True, name="vlm-warmup").start()


# シングルトン
vision_engine = VisionEngine()
