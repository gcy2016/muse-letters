#!/usr/bin/env python3
# ==============================================================================
# 【强制同步规范 / 必读】
# 无论是谁（尤其是 Muse / 小miu，以及团队任何成员），无论是在 GitHub 仓库里改的，
# 还是在本地部署的服务器（新加坡等）、游戏本或任何机器上改的：
# 只要修改了本网关代码（gateway.py），都必须立即把最新代码同步推送回 GitHub 仓库
# （gcy2016/muse-letters -> voice-box/gateway/gateway.py），严禁只改线上/本地不同步仓库！
# （注：密钥文件如 gemini.env / deepseek.env / token.txt 等仍按规定只放本地，不入仓。）
# ==============================================================================
# Voice gateway v2 (streaming pipeline):
# - Two-stage STT: online Paraformer (real-time partials) + SenseVoice (final transcript),
#   with automatic fallback to SenseVoice-only if online model is missing.
# - Streaming /ask (stream=1): DeepSeek SSE -> SentenceSplitter -> parallel edge-tts -> NDJSON chunks;
#   legacy whole-pack JSON preserved when stream is omitted.
# - Preserves /turn, /stt, /ask semantics, X-Voice-Token auth, 3 lanes (chat/web/miu),
#   CANT_DO_MARKERS forced miu handoff (miu-forced), and ask_smart exception -> miu-exc -> llm fallback.
import sys, os, io, json, re, base64, struct, random, subprocess, tempfile, threading, time, uuid, wave, queue, asyncio
from datetime import datetime, timedelta, timezone
import ssl, socket, http.client
import urllib.parse, urllib.request, urllib.error
import concurrent.futures

DATA_DIR = os.environ.get(
    "VG_DATA_DIR",
    "D:/miu/voice-gateway" if os.name == "nt" else "/root/voice-gateway",
).rstrip("/\\")
PYLIBS_DIR = os.environ.get("VG_PYLIBS_DIR", os.path.join(DATA_DIR, "pylibs"))
if PYLIBS_DIR and PYLIBS_DIR not in sys.path:
    sys.path.insert(0, PYLIBS_DIR)
import numpy as np
import sherpa_onnx
try:
    import aiohttp
    import edge_tts
    import edge_tts.communicate as _edge_comm
    from edge_tts.constants import WSS_URL as _EDGE_WSS_URL, WSS_HEADERS as _EDGE_WSS_HEADERS, SEC_MS_GEC_VERSION as _EDGE_GEC_VER
    from edge_tts.drm import DRM as _EDGE_DRM
    _EDGE_SSL_CTX = (
        getattr(_edge_comm, "_SSL_CTX", None)
        or getattr(_edge_comm, "SSL_CTX", None)
        or ssl.create_default_context()
    )
    _edge_cid = _edge_comm.connect_id
    _edge_date = _edge_comm.date_to_string
    _edge_ssml_frame = _edge_comm.ssml_headers_plus_data
    _edge_mkssml = _edge_comm.mkssml
    _edge_parse_hdr = _edge_comm.get_headers_and_data
    _edge_escape = _edge_comm.escape
    _edge_clean_chars = _edge_comm.remove_incompatible_characters
    _EdgeTTSConfig = getattr(_edge_comm, "TTSConfig", None)
    if _EdgeTTSConfig is None:
        try:
            from edge_tts.config import TTSConfig as _EdgeTTSConfig
        except ImportError:
            from edge_tts.data_classes import TTSConfig as _EdgeTTSConfig
    _EDGE_FAST_OK = True
except Exception as _edge_imp_err:
    print("edge_tts fast-pool import disabled:", repr(_edge_imp_err), flush=True)
    aiohttp = None
    _EDGE_FAST_OK = False
    try:
        import edge_tts
    except Exception:
        edge_tts = None
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

BASE = os.environ.get("VG_SENSEVOICE_DIR", os.path.join(DATA_DIR, "model"))
ONLINE_MODEL_ROOT = os.environ.get("VG_ONLINE_MODEL_DIR", os.path.join(DATA_DIR, "models"))
if os.environ.get("VG_TOKEN"):
    TOKEN = os.environ["VG_TOKEN"]
else:
    TOKEN = open(os.environ.get("VG_TOKEN_FILE", os.path.join(DATA_DIR, "token.txt"))).read().strip()
VOICE = os.environ.get("VG_VOICE", "zh-CN-XiaoxiaoNeural")
TTS_PROXY = os.environ.get("VG_TTS_PROXY", "").strip() or None
LLM_PROXY = os.environ.get("VG_LLM_PROXY", "").strip() or None
PORT = int(os.environ.get("VG_PORT", "5055"))
BIND_HOST = os.environ.get("VG_HOST", "0.0.0.0" if os.name == "nt" else "127.0.0.1")

def load_env(path):
    d = {}
    for line in open(path):
        line = line.strip()
        if "=" in line and not line.startswith("#"):
            k, v = line.split("=", 1)
            d[k.strip()] = v.strip().strip('"').strip("'")
    return d

# 2026-12-31 晚：大脑换 Gemini（AI Pro 每月 US$10 赠金抵扣，香港结算账号 01A742）。
# DeepSeek 段注释保留在下方，换回时取消注释并注释 Gemini 段；钥匙 DATA_DIR/gemini.env。
# 钥匙文件（GEMINI_API_KEY=... 一行，不入仓，部署前先放好）：
#   服务器（新加坡）：/root/voice-gateway/gemini.env（DATA_DIR=/root/voice-gateway，已放，chmod 600）
#   游戏本（Windows）：D:/miu/voice-gateway/gemini.env（DATA_DIR 默认 D:/miu/voice-gateway，尚未放，部署前先放）
#   也可用环境变量 VG_GEMINI_ENV 指定钥匙文件路径，或直接设 GEMINI_API_KEY 环境变量。
#   国内游戏本访问 Google Gemini 需在启动脚本设 VG_LLM_PROXY=http://127.0.0.1:10809（海外服务器直连无需设置）。
_DS_ENV_PATH = os.environ.get(
    "VG_GEMINI_ENV",
    os.path.join(DATA_DIR, "gemini.env"),
)
DS_KEY = load_env(_DS_ENV_PATH).get("GEMINI_API_KEY", "") if os.path.exists(_DS_ENV_PATH) else os.environ.get("GEMINI_API_KEY", "")
_LLM_HOST = "generativelanguage.googleapis.com"
_LLM_PATH = "/v1beta/openai/chat/completions"
_LLM_MODEL = "gemini-3.5-flash-lite"
# _DS_ENV_PATH = os.environ.get(
#     "VG_DEEPSEEK_ENV",
#     os.path.join(DATA_DIR, "deepseek.env") if os.path.exists(os.path.join(DATA_DIR, "deepseek.env")) else "/home/ds/.dsh/deepseek.env",
# )
# DS_KEY = load_env(_DS_ENV_PATH).get("DEEPSEEK_API_KEY", "") if os.path.exists(_DS_ENV_PATH) else os.environ.get("DEEPSEEK_API_KEY", "")
# _LLM_HOST = "api.deepseek.com"
# _LLM_PATH = "/chat/completions"
# _LLM_MODEL = "deepseek-chat"
_LLM_URL = f"https://{_LLM_HOST}{_LLM_PATH}"
# _DS_ENV_PATH = os.environ.get(
#     "VG_ZHIPU_ENV",
#     os.path.join(DATA_DIR, "zhipu.env"),
# )
# DS_KEY = load_env(_DS_ENV_PATH).get("ZHIPU_API_KEY", "") if os.path.exists(_DS_ENV_PATH) else os.environ.get("ZHIPU_API_KEY", "")
# _LLM_HOST = "open.bigmodel.cn"
# _LLM_PATH = "/api/paas/v4/chat/completions"
# _LLM_MODEL = "glm-4.7-flash"

RELAY_REPO = "xy123646/voice-relay"  # 2026-12-31 大王版：转交 lulu（原 gcy2016/AI_Corp 转交小miu）
try:
    RELAY_ISSUE = int(json.load(open(os.path.join(DATA_DIR, "relay.json"), encoding="utf-8"))["issue"])
    GH_TOKEN = open(os.path.join(DATA_DIR, "github-token.txt"), encoding="utf-8").read().strip()
except Exception:
    RELAY_ISSUE = 0
    GH_TOKEN = ""

print("loading SenseVoice...", flush=True)
REC = sherpa_onnx.OfflineRecognizer.from_sense_voice(
    model=os.path.join(BASE, "model.int8.onnx"),
    tokens=os.path.join(BASE, "tokens.txt"),
    num_threads=2, use_itn=True, language="zh", debug=False)
print("SenseVoice ready", flush=True)
STT_LOCK = threading.Lock()
ONLINE_STT_LOCK = threading.Lock()

def _find_online_paraformer_files(root_dir):
    candidates = [
        root_dir,
        os.path.join(root_dir, "sherpa-onnx-streaming-paraformer-bilingual-zh-en"),
        os.path.join(root_dir, "sherpa-onnx-streaming-paraformer-trilingual-zh-cantonese-en"),
    ]
    if os.path.isdir(root_dir):
        try:
            for entry in sorted(os.listdir(root_dir)):
                sub = os.path.join(root_dir, entry)
                if os.path.isdir(sub) and "paraformer" in entry.lower() and sub not in candidates:
                    candidates.append(sub)
        except OSError:
            pass
    for d in candidates:
        if not os.path.isdir(d):
            continue
        tok = os.path.join(d, "tokens.txt")
        if not os.path.isfile(tok):
            continue
        enc_int8 = os.path.join(d, "encoder.int8.onnx")
        dec_int8 = os.path.join(d, "decoder.int8.onnx")
        if os.path.isfile(enc_int8) and os.path.isfile(dec_int8):
            return tok, enc_int8, dec_int8
        enc_fp32 = os.path.join(d, "encoder.onnx")
        dec_fp32 = os.path.join(d, "decoder.onnx")
        if os.path.isfile(enc_fp32) and os.path.isfile(dec_fp32):
            return tok, enc_fp32, dec_fp32
    return None

def load_online_paraformer(root_dir):
    found = _find_online_paraformer_files(root_dir)
    if not found:
        print(f"online Paraformer not found under {root_dir!r}; falling back to SenseVoice-only STT", flush=True)
        return None
    tok, enc, dec = found
    try:
        print(f"loading online Paraformer ({os.path.basename(enc)})...", flush=True)
        rec = sherpa_onnx.OnlineRecognizer.from_paraformer(
            tokens=tok,
            encoder=enc,
            decoder=dec,
            num_threads=2,
            sample_rate=16000,
            feature_dim=80,
            enable_endpoint_detection=False,
            rule1_min_trailing_silence=2.4,
            # 2026-12-09 user decision: end-of-speech judgment belongs to the box
            # (local VAD + EOF). The gateway must never push an endpoint frame;
            # recognizer endpoint detection is disabled so is_endpoint() stays False.
            rule2_min_trailing_silence=float(os.environ.get("VG_ENDPOINT_TRAILING_S", "0.4")),
            rule3_min_utterance_length=20.0,
            debug=False,
        )
        print("online Paraformer ready", flush=True)
        return rec
    except Exception as e:
        print(f"online Paraformer load failed ({e!r}); falling back to SenseVoice-only STT", flush=True)
        return None

ONLINE_REC = load_online_paraformer(ONLINE_MODEL_ROOT)

SYSTEM = ("你是小miu，CANYANG 的个人 AI 助手，正在通过语音和他说话。"
          "回复必须简短口语化，一般不超过 60 个汉字，一次只说一件事。"
          "不要用任何 Markdown、列表、代码或表情符号，因为回复会被朗读出来。"
          "不知道的事情就直说不知道。")

WEATHER_CITIES = {"重庆": (29.5637, 106.55), "武汉": (30.5928, 114.3055)}
WMO_CN = {0: "晴", 1: "晴间多云", 2: "多云", 3: "阴", 45: "有雾", 48: "有雾",
          51: "毛毛雨", 53: "毛毛雨", 55: "毛毛雨", 61: "小雨", 63: "中雨",
          65: "大雨", 71: "小雪", 73: "中雪", 75: "大雪", 80: "小阵雨",
          81: "阵雨", 82: "大阵雨", 95: "雷阵雨", 96: "雷阵雨", 99: "雷阵雨"}
WEATHER_WORDS = ("天气", "气温", "下雨", "下雪", "多少度", "冷不冷", "热不热", "带伞")
_weather_cache = {}

def fetch_weather(city):
    now = time.time()
    hit = _weather_cache.get(city)
    if hit and now - hit[0] < 600:
        return hit[1]
    lat, lon = WEATHER_CITIES[city]
    url = ("https://api.open-meteo.com/v1/forecast?latitude=%s&longitude=%s"
           "&current=temperature_2m,weather_code,relative_humidity_2m"
           "&daily=temperature_2m_max,temperature_2m_min,precipitation_probability_max"
           "&timezone=Asia%%2FShanghai&forecast_days=1" % (lat, lon))
    with urllib.request.urlopen(url, timeout=8) as r:
        d = json.load(r)
    cur = d["current"]; day = d["daily"]
    desc = WMO_CN.get(cur["weather_code"], "多云")
    text = ("%s现在%s，气温%s度，湿度%s%%；今天最高%s度、最低%s度，降雨概率%s%%。"
            % (city, desc, round(cur["temperature_2m"]), cur["relative_humidity_2m"],
               round(day["temperature_2m_max"][0]), round(day["temperature_2m_min"][0]),
               day["precipitation_probability_max"][0] or 0))
    _weather_cache[city] = (now, text)
    return text

def weather_context(user_text):
    if not any(w in user_text for w in WEATHER_WORDS):
        return None
    city = "武汉" if "武汉" in user_text else "重庆"
    try:
        data = fetch_weather(city)
        return ("【实时天气数据，刚刚联网查到】%s 请根据这份数据回答他的天气问题，口语化、简短。" % data)
    except Exception:
        return "【提示】天气数据暂时查不到，请如实告诉他现在查不了，别编。"

def stt_samples(samples, sr=16000):
    if samples is None or len(samples) == 0:
        return ""
    with STT_LOCK:
        s = REC.create_stream()
        s.accept_waveform(sr, samples)
        REC.decode_stream(s)
    text = s.result.text or ""
    text = re.sub(r"<\|[^>]*\|>", "", text).strip()
    return text

def stt(wav_path):
    with wave.open(wav_path) as w:
        n = w.getnframes(); sr = w.getframerate()
        data = np.frombuffer(w.readframes(n), dtype=np.int16).astype(np.float32) / 32768.0
    return stt_samples(data, sr)

def decode_audio_bytes_to_f32(audio_bytes):
    """Decode arbitrary audio bytes (WAV/WebM/MP3/Opus) to 16kHz mono float32 waveform."""
    if len(audio_bytes) >= 44 and audio_bytes[:4] == b"RIFF" and audio_bytes[8:12] == b"WAVE":
        try:
            with wave.open(io.BytesIO(audio_bytes)) as w:
                if w.getnchannels() == 1 and w.getsampwidth() == 2 and w.getcomptype() == "NONE":
                    sr = w.getframerate()
                    raw_frames = w.readframes(w.getnframes())
                    if sr == 16000:
                        samples = np.frombuffer(raw_frames, dtype=np.int16).astype(np.float32) / 32768.0
                        return samples, 16000
        except Exception:
            pass
    fd, raw = tempfile.mkstemp(suffix=".bin")
    os.write(fd, audio_bytes)
    os.close(fd)
    wav = raw + ".wav"
    try:
        p = subprocess.run(["ffmpeg", "-y", "-i", raw, "-ar", "16000", "-ac", "1", wav],
                           capture_output=True, timeout=20)
        if p.returncode != 0:
            raise ValueError("audio decode failed")
        with wave.open(wav) as w:
            n = w.getnframes(); sr = w.getframerate()
            samples = np.frombuffer(w.readframes(n), dtype=np.int16).astype(np.float32) / 32768.0
        return samples, sr
    finally:
        for f in (raw, wav):
            try:
                os.unlink(f)
            except OSError:
                pass

class TwoStageASRSession:
    """Stage 1: online Paraformer streaming partials; Stage 2: SenseVoice final pass."""
    def __init__(self, sample_rate=16000):
        self.sample_rate = sample_rate
        self._chunks = []
        self.last_partial = ""
        self._online_rec = ONLINE_REC
        self._stream = self._online_rec.create_stream() if self._online_rec is not None else None
        self._rem_byte = b""
        self._checked_wav_hdr = False
        self._hdr_buf = bytearray()

    @property
    def online_available(self):
        return self._stream is not None

    def accept_pcm16_bytes(self, chunk_bytes):
        if not chunk_bytes:
            return None, False
        if not self._checked_wav_hdr:
            self._hdr_buf.extend(chunk_bytes)
            if len(self._hdr_buf) < 44:
                return None, False
            self._checked_wav_hdr = True
            buf = bytes(self._hdr_buf)
            self._hdr_buf.clear()
            if buf[:4] == b"RIFF" and buf[8:12] == b"WAVE":
                # Strip standard WAV header up to 'data' chunk payload
                idx = buf.find(b"data")
                if 12 <= idx <= 200 and idx + 8 <= len(buf):
                    chunk_bytes = buf[idx + 8:]
                else:
                    chunk_bytes = buf[44:]
            else:
                chunk_bytes = buf
        data = self._rem_byte + chunk_bytes
        if len(data) & 1:
            self._rem_byte = data[-1:]
            data = data[:-1]
        else:
            self._rem_byte = b""
        if not data:
            return None, False
        samples = np.frombuffer(data, dtype="<i2").astype(np.float32) / 32768.0
        return self.accept_float32(samples)

    def accept_float32(self, samples):
        if samples is None or len(samples) == 0:
            return None, False
        self._chunks.append(samples)
        if self._stream is None or self._online_rec is None:
            return None, False
        with ONLINE_STT_LOCK:
            self._stream.accept_waveform(self.sample_rate, samples)
            while self._online_rec.is_ready(self._stream):
                self._online_rec.decode_stream(self._stream)
            txt = (self._online_rec.get_result(self._stream) or "").strip()
            ep = bool(self._online_rec.is_endpoint(self._stream))
        if txt and txt != self.last_partial:
            self.last_partial = txt
            return txt, ep
        return None, ep

    def finish(self):
        if not self._checked_wav_hdr and self._hdr_buf:
            buf = bytes(self._hdr_buf)
            self._hdr_buf.clear()
            self._checked_wav_hdr = True
            if len(buf) > 44 and buf[:4] == b"RIFF" and buf[8:12] == b"WAVE":
                buf = buf[44:]
            if len(buf) >= 2:
                samples = np.frombuffer(buf[:len(buf) - (len(buf) & 1)], dtype="<i2").astype(np.float32) / 32768.0
                self._chunks.append(samples)
        if not self._chunks:
            return "", self.last_partial, self.online_available, None
        full = np.concatenate(self._chunks) if len(self._chunks) > 1 else self._chunks[0]
        tail_delta = None
        if self._stream is not None and self._online_rec is not None:
            with ONLINE_STT_LOCK:
                tail_pad = np.zeros(int(0.5 * self.sample_rate), dtype=np.float32)
                self._stream.accept_waveform(self.sample_rate, tail_pad)
                self._stream.input_finished()
                while self._online_rec.is_ready(self._stream):
                    self._online_rec.decode_stream(self._stream)
                txt = (self._online_rec.get_result(self._stream) or "").strip()
            if txt and txt != self.last_partial:
                self.last_partial = txt
                tail_delta = txt
        final_text = stt_samples(full, self.sample_rate)
        return final_text, self.last_partial, self.online_available, tail_delta

def _llm_urlopen(req, timeout=30):
    if LLM_PROXY:
        p_url = LLM_PROXY if "://" in LLM_PROXY else ("http://" + LLM_PROXY)
        opener = urllib.request.build_opener(
            urllib.request.ProxyHandler({"https": p_url, "http": p_url})
        )
        return opener.open(req, timeout=timeout)
    return urllib.request.urlopen(req, timeout=timeout)

def llm(history, user_text):
    msgs = [{"role": "system", "content": SYSTEM}]
    for h in history[-10:]:
        if h.get("role") in ("user", "assistant") and h.get("content"):
            msgs.append({"role": h["role"], "content": str(h["content"])[:500]})
    ctx = weather_context(user_text)
    if ctx:
        msgs.append({"role": "system", "content": ctx})
    msgs.append({"role": "user", "content": user_text})
    body = json.dumps({"model": _LLM_MODEL, "messages": msgs,
                       "max_tokens": 300, "temperature": 0.7}).encode()
    req = urllib.request.Request(_LLM_URL, data=body,
        headers={"Authorization": "Bearer " + DS_KEY, "Content-Type": "application/json"})
    with _llm_urlopen(req, timeout=30) as r:
        data = json.load(r)
    return data["choices"][0]["message"]["content"].strip()

TAVILY_KEY = ""
try:
    TAVILY_KEY = open(os.path.join(DATA_DIR, "tavily.key"), encoding="utf-8").read().strip()
except Exception:
    pass

def tavily_search(query):
    body = json.dumps({"api_key": TAVILY_KEY, "query": query,
                       "max_results": 5, "search_depth": "basic"}).encode()
    req = urllib.request.Request("https://api.tavily.com/search", data=body,
        headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=12) as r:
        data = json.load(r)
    parts = []
    for item in data.get("results", [])[:5]:
        t = (item.get("title") or "").strip()
        c = (item.get("content") or "").strip()[:400]
        if c:
            parts.append(f"【{t}】{c}")
    return "\n".join(parts)

def llm_web(history, user_text):
    ctx = tavily_search(user_text)
    if not ctx:
        return None
    msgs = [{"role": "system", "content": SYSTEM},
            {"role": "system", "content": "下面是刚联网搜到的最新资料，回答时以它为准；资料里没有的别编造，可以直说没查到。资料：\n" + ctx}]
    for h in history[-6:]:
        if h.get("role") in ("user", "assistant") and h.get("content"):
            msgs.append({"role": h["role"], "content": str(h["content"])[:500]})
    msgs.append({"role": "user", "content": user_text})
    body = json.dumps({"model": _LLM_MODEL, "messages": msgs,
                       "max_tokens": 300, "temperature": 0.5}).encode()
    req = urllib.request.Request(_LLM_URL, data=body,
        headers={"Authorization": "Bearer " + DS_KEY, "Content-Type": "application/json"})
    with _llm_urlopen(req, timeout=30) as r:
        data = json.load(r)
    return data["choices"][0]["message"]["content"].strip()

SYSTEM_SMART = ("你是噜噜大王的语音助手，正在通过语音和她说话。"  # 2026-12-31 大王版：原「你是小miu，CANYANG 的个人 AI 助手」
          "回复必须简短口语化，一般不超过 60 个汉字，一次只说一件事。"
          "不要用任何 Markdown、列表、代码或表情符号，因为回复会被朗读出来。"
          "你有四个工具：play_song 用来直接在音箱上播放歌曲（用户想听歌、点歌、按心情/场景/风格/歌手推荐并播放时直接选一首具体歌曲调用它，绝不要说放不了或转交 lulu）；"
          "manage_alarm 用来设置、查询或取消闹钟和倒计时提醒（不要把闹钟和倒计时转交 lulu）；"
          "web_search 用来联网查最新信息（天气、新闻、价格、路线、知识等）；"
          "ask_miu 用来把涉及噜噜大王本人的私事（她的邮箱、快递、日历、设备、电脑、账号）"
          "或需要真正动手执行的外部动作（开关设备、关电脑、发消息、查她的东西）转交给她的个人 Agent lulu，"
          "因为只有 lulu 能访问她的账号和设备，你不能。普通闲聊和你能直接答的问题就直接答，"
          "不要动不动就调用工具。实时信息不确定时先搜，不要编造。")

TOOLS = [
    {"type": "function", "function": {
        "name": "play_song",
        "description": "在音箱盒子上直接播放一首指定歌曲。当用户想听歌、点歌、按心情/场景/风格/歌手随便放一首歌（例如「来首适合下雨天听的歌」「帮我随便放一首林俊杰的歌」「放首轻松的歌」）时，直接挑选一首最合适的具体歌曲名和歌手调用本工具。",
        "parameters": {"type": "object",
                       "properties": {
                           "title": {"type": "string", "description": "具体歌曲名（不含书名号）"},
                           "artist": {"type": "string", "description": "歌手名（可选）"},
                       },
                       "required": ["title"]}}},
    {"type": "function", "function": {
        "name": "manage_alarm",
        "description": "在语音盒子上设置定点闹钟、每天重复闹钟、倒计时提醒，或查询/取消已设闹钟。时间一律按北京时间（24小时制）处理。",
        "parameters": {"type": "object",
                       "properties": {
                           "action": {
                               "type": "string",
                               "enum": ["set_alarm", "set_timer", "list", "cancel"],
                               "description": "操作类型：set_alarm 定点闹钟，set_timer 倒计时，list 查询闹钟，cancel 取消闹钟",
                           },
                           "hour": {"type": "integer", "description": "24小时制小时（0-23），set_alarm 必填"},
                           "minute": {"type": "integer", "description": "分钟（0-59），默认 0"},
                           "day_offset": {"type": "integer", "description": "日期偏移：0=今天，1=明天，2=后天；省略时若今天已过则自动顺延到明天"},
                           "repeat": {"type": "string", "enum": ["once", "daily"], "description": "once 单次，daily 每天重复"},
                           "seconds": {"type": "integer", "description": "倒计时秒数（3-86400），set_timer 必填"},
                           "content": {"type": "string", "description": "提醒事项内容（可选，如 起床/开会/吃药）"},
                           "query": {"type": "string", "description": "cancel 时匹配关键词或 all 表示全部取消（如 all/起床/7点半/last）"},
                       },
                       "required": ["action"]}}},
    {"type": "function", "function": {
        "name": "web_search",
        "description": "联网搜索最新信息。当问题涉及实时或外部事实（天气、新闻、价格、汇率、路线、营业时间、知识查询等），而你不确定或需要最新数据时调用。",
        "parameters": {"type": "object",
                       "properties": {"query": {"type": "string", "description": "搜索关键词"}},
                       "required": ["query"]}}},
    {"type": "function", "function": {
        "name": "ask_miu",
        "description": "把请求转交给噜噜大王的个人 Agent lulu 处理。当请求涉及用户本人的私事（她的邮箱、快递、日历、设备、电脑、账号）或需要真正动手执行的外部动作（开关设备、关电脑、发消息、查她的东西）时调用。不要用于点歌或闹钟。",
        "parameters": {"type": "object",
                       "properties": {"request": {"type": "string", "description": "用户原话或整理后的请求"}},
                       "required": ["request"]}}},
]

# --- Persistent HTTPS Keep-Alive pool for DeepSeek API ---

_DS_HOST = _LLM_HOST
_DS_SSL_CTX = ssl.create_default_context()
_DS_POOL_LOCK = threading.Lock()
_DS_IDLE_CONNS = []  # LIFO list of (HTTPSConnection, last_used_monotonic)
_DS_MAX_POOL = 4
_DS_MAX_IDLE_S = 45.0

def _open_ds_conn(timeout=40):
    if LLM_PROXY:
        p_url = LLM_PROXY if "://" in LLM_PROXY else ("http://" + LLM_PROXY)
        pu = urllib.parse.urlsplit(p_url)
        conn = http.client.HTTPSConnection(
            pu.hostname or "127.0.0.1",
            pu.port or 10809,
            timeout=timeout,
            context=_DS_SSL_CTX,
        )
        conn.set_tunnel(_DS_HOST, 443)
    else:
        conn = http.client.HTTPSConnection(_DS_HOST, 443, timeout=timeout, context=_DS_SSL_CTX)
    conn.connect()
    if conn.sock is not None:
        try:
            conn.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        except OSError:
            pass
    return conn

def _acquire_ds_conn(timeout=40):
    now = time.monotonic()
    with _DS_POOL_LOCK:
        while _DS_IDLE_CONNS:
            conn, last_ts = _DS_IDLE_CONNS.pop()
            if conn.sock is not None and (now - last_ts) < _DS_MAX_IDLE_S:
                conn.timeout = timeout
                return conn, True
            try:
                conn.close()
            except Exception:
                pass
    return _open_ds_conn(timeout=timeout), False

def _release_ds_conn(conn):
    if conn is None or conn.sock is None:
        return
    with _DS_POOL_LOCK:
        if len(_DS_IDLE_CONNS) < _DS_MAX_POOL:
            _DS_IDLE_CONNS.append((conn, time.monotonic()))
            return
    try:
        conn.close()
    except Exception:
        pass

def _prewarm_ds_conn(warm_prefix_cache=False):
    if not DS_KEY:
        return
    try:
        if warm_prefix_cache:
            # Single 1-token request at server startup warms both Keep-Alive TLS and DeepSeek prefix KV cache
            msgs = [{"role": "system", "content": SYSTEM_SMART}, {"role": "user", "content": "好"}]
            payload = {"model": _LLM_MODEL, "messages": msgs, "tools": TOOLS,
                       "tool_choice": "auto", "max_tokens": 1, "temperature": 0.0}
            conn, resp = _ds_post(json.dumps(payload).encode(), timeout=15)
            try:
                resp.read()
                if resp.status < 400 and not resp.will_close:
                    _release_ds_conn(conn)
                    conn = None
            finally:
                if conn is not None:
                    try:
                        conn.close()
                    except Exception:
                        pass
            return
        with _DS_POOL_LOCK:
            if _DS_IDLE_CONNS:
                return
        conn = _open_ds_conn(timeout=15)
        _release_ds_conn(conn)
    except Exception:
        pass

def _ds_post(body_bytes, timeout=40):
    headers = {
        "Authorization": "Bearer " + DS_KEY,
        "Content-Type": "application/json",
        "Connection": "keep-alive",
    }
    conn, reused = _acquire_ds_conn(timeout=timeout)
    try:
        conn.request("POST", _LLM_PATH, body=body_bytes, headers=headers)
        resp = conn.getresponse()
        return conn, resp
    except (http.client.HTTPException, OSError, ssl.SSLError, EOFError):
        try:
            conn.close()
        except Exception:
            pass
        if not reused:
            raise
        conn = _open_ds_conn(timeout=timeout)
        try:
            conn.request("POST", _LLM_PATH, body=body_bytes, headers=headers)
            resp = conn.getresponse()
            return conn, resp
        except Exception:
            try:
                conn.close()
            except Exception:
                pass
            raise

def ds_chat(msgs, tools=None):
    payload = {"model": _LLM_MODEL, "messages": msgs,
               "max_tokens": 400, "temperature": 0.6}
    if tools:
        payload["tools"] = tools
        payload["tool_choice"] = "auto"
    body = json.dumps(payload).encode()
    conn, resp = _ds_post(body, timeout=40)
    try:
        raw = resp.read()
        if resp.status >= 400:
            raise urllib.error.HTTPError(
                _LLM_URL,
                resp.status, resp.reason, resp.headers, io.BytesIO(raw),
            )
        if not resp.will_close:
            _release_ds_conn(conn)
            conn = None
        return json.loads(raw.decode("utf-8"))
    finally:
        if conn is not None:
            try:
                conn.close()
            except Exception:
                pass

def ds_chat_stream(msgs, tools=None, on_delta=None):
    """SSE streaming variant of ds_chat over persistent Keep-Alive TLS.
    Returns {"role": "assistant", "content": str, ["tool_calls": list]}."""
    payload = {"model": _LLM_MODEL, "messages": msgs,
               "max_tokens": 400, "temperature": 0.6, "stream": True}
    if tools:
        payload["tools"] = tools
        payload["tool_choice"] = "auto"
    body = json.dumps(payload).encode()
    content_parts = []
    tcs_by_idx = {}
    conn, resp = _ds_post(body, timeout=40)
    clean_eof = False
    try:
        if resp.status >= 400:
            raw_err = resp.read()
            raise urllib.error.HTTPError(
                _LLM_URL,
                resp.status, resp.reason, resp.headers, io.BytesIO(raw_err),
            )
        while True:
            raw_line = resp.readline()
            if not raw_line:
                clean_eof = True
                break
            line = raw_line.decode("utf-8", errors="replace").strip()
            if not line or not line.startswith("data:"):
                continue
            data_str = line[5:].strip()
            if data_str == "[DONE]":
                clean_eof = True
                break
            chunk = json.loads(data_str)
            choices = chunk.get("choices") or []
            if not choices:
                continue
            delta = choices[0].get("delta") or {}
            for tc in (delta.get("tool_calls") or []):
                idx = tc.get("index", 0)
                entry = tcs_by_idx.setdefault(idx, {
                    "id": "", "type": "function",
                    "function": {"name": "", "arguments": ""}
                })
                if tc.get("id"):
                    entry["id"] += tc["id"]
                fn = tc.get("function") or {}
                if fn.get("name"):
                    entry["function"]["name"] += fn["name"]
                if fn.get("arguments"):
                    entry["function"]["arguments"] += fn["arguments"]
            piece = delta.get("content")
            if piece:
                content_parts.append(piece)
                if on_delta is not None:
                    stop = on_delta(piece, bool(tcs_by_idx))
                    if stop:
                        break
        if clean_eof and not resp.will_close:
            resp.read()
            _release_ds_conn(conn)
            conn = None
    finally:
        if conn is not None:
            try:
                conn.close()
            except Exception:
                pass
    tool_calls = [tcs_by_idx[k] for k in sorted(tcs_by_idx.keys())]
    msg = {"role": "assistant", "content": "".join(content_parts)}
    if tool_calls:
        msg["tool_calls"] = tool_calls
    return msg


CANT_DO_MARKERS = ("办不了", "做不到", "帮不了", "不能帮", "没有权限",
                   "无法访问", "没办法", "转给lulu", "转交lulu", "要不要转",
                   "只有lulu", "lulu才能", "我不能直接", "我这边没法")

_MAYBE_CANT_DO_HINTS = CANT_DO_MARKERS + (
    "抱歉", "不好意思", "对不起", "很遗憾", "恐怕", "爱莫能助", "无能为力",
    "我无法", "我没有权限", "我没法", "我不能", "我办不到",
    "我查不到", "我查不了", "我看不到", "我看不见", "我进不去", "我打不开",
    "我操作不了", "我控制不了", "我关不了", "我开不了", "我发不了",
    "我改不了", "我删不了", "我拿不到", "我访问不了", "我处理不了",
    "没权限", "无权访问", "lulu", "转交", "转给",
)

_MAYBE_CANT_DO_RE = re.compile(
    r"(查|看|进|打|操作|控制|访问|连接|获取|读取|修改|删除|发送|处理|执行|开关|关闭|打开|替你|帮你)"
    r"(不了|不到|不开|不去|不上)"
)

_HIGH_RISK_USER_HINTS = (
    "邮箱", "邮件", "快递", "日历", "提醒", "微信", "钉钉", "淘宝", "订单",
    "盒子", "发帖", "关电脑", "开电脑", "关机", "开机", "设备", "账号", "密码",
    "帮我发", "帮我买", "帮我订", "帮我打", "帮我关", "帮我开", "帮我查",
)

def _looks_cant_do(text):
    if not text:
        return False
    return any(m in text for m in CANT_DO_MARKERS)

def _maybe_cant_do(text):
    if not text:
        return False
    if any(m in text for m in _MAYBE_CANT_DO_HINTS):
        return True
    return bool(_MAYBE_CANT_DO_RE.search(text))

def _relay_answer(history, user_text, lane="miu"):
    if not (RELAY_ISSUE and GH_TOKEN):
        return "lulu的转接还没配置好，这次没有发出去。", "miu-unconfigured"
    reply = ask_miu(history, user_text)
    if reply:
        return reply, lane
    return "我已经转给lulu了，暂时还没收到回复。", "miu-timeout"


def _force_miu(history, user_text):
    return _relay_answer(history, user_text, "miu-forced")


# ---------------- voice timer: fully local, no LLM ----------------
# "N\u5206\u949f\u540e\u53eb\u6211\u4e00\u58f0" style requests: ack at once, count down in the
# gateway, then push the announcement to the box via its LAN /play endpoint.
TIMER_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "timer_audio")
BOX_HTTPS = os.environ.get("VG_BOX_URL", "https://192.168.31.45")
_last_box_ip = ["192.168.31.45"]
GW_LAN_BASE = os.environ.get("VG_LAN_BASE", "http://192.168.31.32:5055").rstrip("/")
GW_WG_BASE = os.environ.get("VG_WG_BASE", "http://10.99.0.1:5055").rstrip("/")
GW_PUBLIC_BASE = os.environ.get("VG_PUBLIC_BASE", "").rstrip("/")
RELAY_OPS_URL = os.environ.get("VG_RELAY_OPS_URL", "").strip()
RELAY_OPS_TOKEN = os.environ.get("VG_RELAY_OPS_TOKEN", "").strip()
RELAY_CONFIG_PATH = os.environ.get("VG_RELAY_CONFIG", "").strip()
RELAY_BOX_ID = os.environ.get("VG_RELAY_BOX_ID", "").strip()
_wg_signal_lock = threading.Lock()
_wg_signal_peers = {}

def _active_audio_base():
    if GW_PUBLIC_BASE:
        return GW_PUBLIC_BASE
    ip = _last_box_ip[0] or ""
    if ip.startswith("10.99."):
        return GW_WG_BASE
    return GW_LAN_BASE
_BJT = timezone(timedelta(hours=8))
ALARMS_FILE = os.path.join(DATA_DIR, "alarms.json")
ALARM_RINGTONE_PATH = os.environ.get(
    "VG_ALARM_RINGTONE",
    os.path.join(DATA_DIR, "alarm_ringtone.mp3"),
).strip()
ALARM_RINGTONE_DUR = int(os.environ.get("VG_ALARM_RINGTONE_DUR", "300") or "300")
_timers = {}
_timers_lock = threading.Lock()
_timer_counter = [0]
_alarms = []
_alarms_lock = threading.Lock()
_alarm_seq = [0]
_alarm_sched_started = [False]
_last_alarm_id = [""]

_CN_DIGITS = {"\u96f6": 0, "\u4e00": 1, "\u4e8c": 2, "\u4e24": 2, "\u4e09": 3, "\u56db": 4,
              "\u4e94": 5, "\u516d": 6, "\u4e03": 7, "\u516b": 8, "\u4e5d": 9}

def _cn_to_int(s):
    if not s:
        return None
    if s.isdigit():
        return int(s)
    total, num = 0, 0
    for ch in s:
        if ch in _CN_DIGITS:
            num = _CN_DIGITS[ch]
        elif ch == "\u5341":
            total += (num or 1) * 10
            num = 0
        elif ch == "\u767e":
            total += (num or 1) * 100
            num = 0
        else:
            return None
    return total + num

_TIMER_RE = re.compile(
    r"(|\d+|[\u96f6\u4e00\u4e8c\u4e24\u4e09\u56db\u4e94\u516d\u4e03\u516b\u4e5d\u5341\u767e]+)\s*"
    r"(\u79d2\u949f|\u79d2|\u5206\u949f|\u5206|\u5c0f\u65f6|\u949f\u5934)"
    r"\s*(?:\u4e4b\u540e|\u4ee5\u540e|\u540e)\s*"
    r"(?:\u53eb\u6211|\u558a\u6211|\u63d0\u9192\u6211|\u53eb\u9192\u6211|\u95f9\u949f|\u54cd)(?:\u4e00\u58f0)?[\uff0c,\u3001]?\s*(.*)")

_TIMER_ALT_RE = re.compile(
    r"(?:\u5b9a|\u8bbe|\u8bbe\u7f6e|\u5f00|\u6765|\u52a0)(?:\u4e00\u4e2a|\u4e2a|\u4e00\u4e0b)?\s*"
    r"(|\d+|[\u96f6\u4e00\u4e8c\u4e24\u4e09\u56db\u4e94\u516d\u4e03\u516b\u4e5d\u5341\u767e]+)\s*"
    r"(\u79d2\u949f|\u79d2|\u5206\u949f|\u5206|\u5c0f\u65f6|\u949f\u5934)\s*"
    r"(?:\u4e4b\u540e|\u4ee5\u540e|\u540e)?\s*(?:\u7684)?\s*"
    r"(?:\u5012\u8ba1\u65f6|\u8ba1\u65f6\u5668|\u95f9\u949f|\u63d0\u9192)[\uff0c,\u3001]?\s*(.*)")

def _parse_dur_match(user_text, m):
    num_s, unit = m.group(1), m.group(2)
    content = (m.group(3) or "").strip(" \u3002\uff01!\uff1f?\uff0c,")
    mult = 1 if unit.startswith("\u79d2") else (60 if unit.startswith("\u5206") else 3600)
    if num_s == "":
        if m.start(2) == 0 or user_text[m.start(2) - 1] != "\u534a":
            return None
        secs = mult // 2
    else:
        n = _cn_to_int(num_s)
        if not n or n <= 0:
            return None
        secs = n * mult
    if secs < 3 or secs > 24 * 3600:
        return None
    return secs, content

def _timer_parse(user_text):
    text = user_text or ""
    m = _TIMER_RE.search(text)
    if m:
        res = _parse_dur_match(text, m)
        if res:
            return res
    m2 = _TIMER_ALT_RE.search(text)
    if m2:
        res = _parse_dur_match(text, m2)
        if res:
            return res
    return None

def _now_bjt():
    return datetime.now(_BJT)

def _save_alarms_locked():
    try:
        os.makedirs(os.path.dirname(ALARMS_FILE) or ".", exist_ok=True)
        tmp = ALARMS_FILE + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump({"seq": _alarm_seq[0], "alarms": _alarms}, f, ensure_ascii=False, indent=2)
        os.replace(tmp, ALARMS_FILE)
    except Exception as e:
        _timer_log(f"save alarms err: {e!r}")

def _format_bjt_time(hour, minute):
    if hour < 6:
        period = "凌晨"
        h12 = hour
    elif hour < 12:
        period = "早上"
        h12 = hour
    elif hour == 12:
        period = "中午"
        h12 = 12
    elif hour < 18:
        period = "下午"
        h12 = hour - 12
    else:
        period = "晚上"
        h12 = hour - 12
    if minute == 0:
        m_str = "整"
    elif minute == 30:
        m_str = "半"
    elif minute < 10:
        m_str = f"零{minute}分"
    else:
        m_str = f"{minute}分"
    return f"{period}{h12}点{m_str}"

def _format_alarm_when(item, now_dt=None):
    now_dt = now_dt or _now_bjt()
    if item.get("repeat") == "daily":
        return "每天" + _format_bjt_time(int(item["hour"]), int(item["minute"]))
    fire_dt = datetime.fromtimestamp(item["fire_ts"], _BJT)
    delta_days = (fire_dt.date() - now_dt.date()).days
    if delta_days == 0:
        day_lbl = "今天"
    elif delta_days == 1:
        day_lbl = "明天"
    elif delta_days == 2:
        day_lbl = "后天"
    else:
        day_lbl = f"{fire_dt.month}月{fire_dt.day}日"
    return day_lbl + _format_bjt_time(fire_dt.hour, fire_dt.minute)

def _compute_alarm_fire_ts(hour, minute, day_offset=None, repeat="once", now_dt=None):
    now_dt = now_dt or _now_bjt()
    hour = int(hour)
    minute = int(minute)
    if not (0 <= hour <= 23 and 0 <= minute <= 59):
        return None
    if repeat == "daily":
        target = now_dt.replace(hour=hour, minute=minute, second=0, microsecond=0)
        if target <= now_dt + timedelta(seconds=2):
            target += timedelta(days=1)
        return target.timestamp()
    if day_offset is not None:
        target = (now_dt + timedelta(days=int(day_offset))).replace(
            hour=hour, minute=minute, second=0, microsecond=0)
        if target <= now_dt + timedelta(seconds=2):
            return None
        return target.timestamp()
    target = now_dt.replace(hour=hour, minute=minute, second=0, microsecond=0)
    if target <= now_dt + timedelta(seconds=2):
        target += timedelta(days=1)
    return target.timestamp()

_ALARM_TIME_RE = re.compile(
    r"(?P<day>每天|每日|天天|大后天|后天|明天|明早|明晚|今天|今早|今晚)?\s*"
    r"(?P<period>凌晨|半夜|早上|早晨|清晨|上午|中午|下午|傍晚|晚上|晚间|夜里)?\s*"
    r"(?P<hour>\d{1,2}|[零一二两三四五六七八九十]+)\s*"
    r"(?:(?P<colon>[:：])\s*(?P<cmin>\d{1,2})|"
    r"(?:点钟|点|时)\s*(?P<min>整|半|一刻|三刻|\d{1,2}|[零一二两三四五六七八九十]+)?\s*(?:分)?)")

_ALARM_INTENT_RE = re.compile(r"闹钟|叫醒|叫我|喊我|提醒我|提醒一下|定个|定一个|设个|设一个|设置.*闹钟")
_ALARM_LIST_RE = re.compile(
    r"(?:有哪些|有什么|几个|多少个|查一下|查查|查询|看看|查看|列出|都有哪些|定了哪些|设了哪些).*"
    r"(?:闹钟|提醒|倒计时|计时器)|(?:闹钟|提醒|倒计时|计时器)(?:列表|有哪些|有几个|几点|什么时候)")
_ALARM_CANCEL_RE = re.compile(
    r"(?:取消|删除|删掉|关掉|关闭|清空|清除|撤掉|撤销|不要)(?:掉|了)?.*"
    r"(?:闹钟|提醒|倒计时|计时器)|把.*(?:闹钟|提醒|倒计时|计时器).*(?:取消|删除|删掉|关掉|关闭|清空|清除)")

def _parse_minute_token(tok):
    if not tok or tok == "整":
        return 0
    if tok == "半":
        return 30
    if tok == "一刻":
        return 15
    if tok == "三刻":
        return 45
    if tok.isdigit():
        return int(tok)
    if tok.startswith("零") and len(tok) > 1:
        v = _cn_to_int(tok[1:])
        return v
    return _cn_to_int(tok)

def _extract_alarm_content(text, time_span):
    # Extract reminder content after action verb or around the alarm phrase
    after = text[time_span[1]:]
    m_act = re.search(r"(?:叫醒我|叫我|喊我|提醒我|提醒一下)(?:一声|一下)?[，,、\s]*(.*)", after)
    if m_act:
        c = m_act.group(1)
    else:
        m_pre = re.search(r"(?:闹钟)[，,、\s]*(.*)", after)
        c = m_pre.group(1) if m_pre else ""
    c = re.sub(r"^(?:的闹钟|闹钟|一声|一下|吧|呀|啊|哦)+", "", (c or "").strip())
    c = re.sub(r"(?:的闹钟|闹钟|一声|吧|呀|啊|哦|了)$", "", c.strip())
    c = c.strip(" 。！!？?，,、")
    if c in ("的", "了", "一下", "一声", "闹钟", "提醒", "起来"):
        return ""
    return c[:40]

def _alarm_parse(user_text):
    text = (user_text or "").strip()
    if not text or not _ALARM_INTENT_RE.search(text):
        return None
    if _ALARM_CANCEL_RE.search(text) or _ALARM_LIST_RE.search(text):
        return None
    m = _ALARM_TIME_RE.search(text)
    if not m:
        return None
    hour_s = m.group("hour")
    hour = int(hour_s) if hour_s.isdigit() else _cn_to_int(hour_s)
    if hour is None or hour < 0 or hour > 24:
        return None
    if m.group("colon"):
        minute = int(m.group("cmin"))
    else:
        minute = _parse_minute_token(m.group("min"))
    if minute is None or not (0 <= minute <= 59):
        return None

    day_tok = m.group("day") or ""
    period = m.group("period") or ""
    repeat = "once"
    day_offset = None
    if day_tok in ("每天", "每日", "天天"):
        repeat = "daily"
    elif day_tok == "今天":
        day_offset = 0
    elif day_tok == "今早":
        day_offset = 0
        period = period or "早上"
    elif day_tok == "今晚":
        day_offset = 0
        period = period or "晚上"
    elif day_tok == "明天":
        day_offset = 1
    elif day_tok == "明早":
        day_offset = 1
        period = period or "早上"
    elif day_tok == "明晚":
        day_offset = 1
        period = period or "晚上"
    elif day_tok == "后天":
        day_offset = 2
    elif day_tok == "大后天":
        day_offset = 3

    now_dt = _now_bjt()
    if period in ("下午", "傍晚", "晚上", "晚间", "夜里"):
        if 1 <= hour <= 11:
            hour += 12
        elif hour == 12 and period in ("晚上", "晚间", "夜里"):
            hour = 0
    elif period == "中午":
        if 1 <= hour <= 4:
            hour += 12
    elif period in ("凌晨", "半夜"):
        if hour == 12:
            hour = 0
    elif period in ("早上", "早晨", "清晨", "上午"):
        if hour == 12:
            hour = 0
    else:
        if hour == 24:
            hour = 0
        elif 1 <= hour <= 11 and repeat == "once" and day_offset is None:
            # Ambiguous 1..11 without AM/PM and without explicit date:
            # pick today AM if still ahead, else today PM if still ahead, else tomorrow AM.
            cand_am = now_dt.replace(hour=hour, minute=minute, second=0, microsecond=0)
            cand_pm = now_dt.replace(hour=hour + 12, minute=minute, second=0, microsecond=0)
            if cand_am <= now_dt + timedelta(seconds=2) and cand_pm > now_dt + timedelta(seconds=2):
                hour += 12
    if hour == 24:
        hour = 0

    fire_ts = _compute_alarm_fire_ts(hour, minute, day_offset=day_offset, repeat=repeat, now_dt=now_dt)
    if fire_ts is None:
        return None
    content = _extract_alarm_content(text, m.span())
    return {
        "hour": hour,
        "minute": minute,
        "fire_ts": fire_ts,
        "repeat": repeat,
        "content": content,
    }

def _add_alarm_entry(kind, fire_ts, hour=None, minute=None, repeat="once", content="", duration_s=0):
    _ensure_alarm_scheduler()
    with _alarms_lock:
        _alarm_seq[0] += 1
        aid = f"{'t' if kind == 'timer' else 'a'}{_alarm_seq[0]}"
        fire_dt = datetime.fromtimestamp(fire_ts, _BJT)
        item = {
            "id": aid,
            "kind": kind,
            "fire_ts": float(fire_ts),
            "hour": int(fire_dt.hour if hour is None else hour),
            "minute": int(fire_dt.minute if minute is None else minute),
            "repeat": repeat if repeat in ("once", "daily") else "once",
            "content": (content or "").strip(),
            "duration_s": int(duration_s or 0),
            "created_at": time.time(),
        }
        _alarms.append(item)
        _alarms.sort(key=lambda x: x["fire_ts"])
        _last_alarm_id[0] = aid
        _save_alarms_locked()
    return item

def _list_alarms_reply():
    _ensure_alarm_scheduler()
    now_dt = _now_bjt()
    with _alarms_lock:
        items = list(_alarms)
    if not items:
        return "你现在没有设置闹钟或提醒。"
    parts = []
    for it in items[:6]:
        when = _format_alarm_when(it, now_dt)
        c = it.get("content")
        parts.append(f"{when}{c}" if c else when)
    extra = f"等共{len(items)}个" if len(items) > 6 else ""
    return f"你现在有{len(items)}个闹钟或提醒：{'，'.join(parts)}{extra}。"

def _cancel_alarms_reply(query=""):
    _ensure_alarm_scheduler()
    q = (query or "").strip()
    now_dt = _now_bjt()
    with _alarms_lock:
        if not _alarms:
            return "你现在没有正在生效的闹钟或提醒。"
        if q.lower() in ("all", "全部", "所有") or any(w in q for w in ("所有", "全部", "清空", "都")):
            cnt = len(_alarms)
            _alarms.clear()
            _save_alarms_locked()
            _timer_log(f"cancelled all {cnt} alarms")
            return f"好的，已经帮你取消了全部{cnt}个闹钟和提醒。"

        matched = []
        # Try matching explicit hour/minute mentioned in cancel phrase
        m_t = _ALARM_TIME_RE.search(q)
        target_hm = None
        if m_t:
            hs = m_t.group("hour")
            h = int(hs) if hs.isdigit() else _cn_to_int(hs)
            mn = int(m_t.group("cmin")) if m_t.group("colon") else _parse_minute_token(m_t.group("min"))
            if h is not None and mn is not None:
                target_hm = (h % 24, mn)
        if target_hm is not None:
            th, tm = target_hm
            for it in _alarms:
                if int(it["minute"]) == tm and (int(it["hour"]) == th or int(it["hour"]) % 12 == th % 12):
                    matched.append(it)
        elif "倒计时" in q or "计时器" in q:
            matched = [it for it in _alarms if it.get("kind") == "timer"]
        elif q.lower() in ("last", "") or any(w in q for w in ("刚才", "刚刚", "最近", "最后一个", "这个", "那个")):
            if _last_alarm_id[0]:
                matched = [it for it in _alarms if it["id"] == _last_alarm_id[0]]
            if not matched:
                matched = [max(_alarms, key=lambda x: x.get("created_at", 0))]
        else:
            # Content substring match
            clean_q = re.sub(r"(?:取消|删除|删掉|关掉|关闭|把|这个|那个|的|闹钟|提醒|倒计时|计时器)", "", q).strip(" 。！!？?，,")
            if clean_q:
                matched = [it for it in _alarms if clean_q in (it.get("content") or "") or clean_q in _format_alarm_when(it, now_dt)]
            if not matched and len(_alarms) == 1:
                matched = [_alarms[0]]
            elif not matched and not clean_q:
                matched = [max(_alarms, key=lambda x: x.get("created_at", 0))]

        if not matched:
            return "没找到匹配的闹钟，你可以先问我有哪些闹钟。"
        mids = {it["id"] for it in matched}
        _alarms[:] = [it for it in _alarms if it["id"] not in mids]
        _save_alarms_locked()

    desc = "、".join(_format_alarm_when(it, now_dt) + (it.get("content") or "") for it in matched[:3])
    _timer_log(f"cancelled {len(matched)} alarm(s): {desc}")
    return f"好的，已经帮你取消了{desc}的闹钟。"

def _dur_spoken(secs):
    if secs % 3600 == 0:
        return f"{secs // 3600}\u5c0f\u65f6"
    if secs % 60 == 0:
        return f"{secs // 60}\u5206\u949f"
    if secs >= 3600:
        return f"{secs // 3600}\u5c0f\u65f6{secs % 3600 // 60}\u5206\u949f"
    if secs >= 60:
        return f"{secs // 60}\u5206{secs % 60}\u79d2"
    return f"{secs}\u79d2"

def _timer_log(msg):
    line = f"{time.strftime('%H:%M:%S')} {msg}"
    print("timer:", msg, flush=True)
    try:
        os.makedirs(TIMER_DIR, exist_ok=True)
        with open(os.path.join(TIMER_DIR, "timer.log"), "a", encoding="utf-8") as f:
            f.write(line + "\n")
    except Exception:
        pass

def _note_box_ip(ip):
    if ip and ip not in ("127.0.0.1", "::1") and not ip.startswith("127."):
        _last_box_ip[0] = ip

def _encode_media_url(url):
    p = urllib.parse.urlsplit(str(url or "").strip())
    path = urllib.parse.quote(p.path, safe="/:@!$&'()*+,;=%")
    return urllib.parse.urlunsplit((p.scheme, p.netloc, path, p.query, p.fragment))

def _relay_ops_token():
    if RELAY_OPS_TOKEN:
        return RELAY_OPS_TOKEN
    if RELAY_CONFIG_PATH and os.path.exists(RELAY_CONFIG_PATH):
        try:
            cfg = json.load(open(RELAY_CONFIG_PATH, encoding="utf-8"))
            return str(cfg.get("admin_token", "")).strip()
        except Exception:
            pass
    return ""


def _ws_read_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise EOFError("ws eof")
        buf.extend(chunk)
    return bytes(buf)


def _ws_recv_text(sock):
    while True:
        hdr = _ws_read_exact(sock, 2)
        op = hdr[0] & 0x0F
        masked = (hdr[1] & 0x80) != 0
        length = hdr[1] & 0x7F
        if length == 126:
            length = struct.unpack("!H", _ws_read_exact(sock, 2))[0]
        elif length == 127:
            length = struct.unpack("!Q", _ws_read_exact(sock, 8))[0]
        mask = _ws_read_exact(sock, 4) if masked else b""
        payload = _ws_read_exact(sock, length) if length else b""
        if masked:
            payload = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
        if op == 1:
            return payload.decode("utf-8", errors="replace")
        if op == 8:
            return None
        if op == 9:
            _ws_send_frame(sock, 10, payload)


def _ws_send_frame(sock, opcode, payload):
    mask = os.urandom(4)
    n = len(payload)
    out = bytearray([0x80 | (opcode & 0x0F)])
    if n < 126:
        out.append(0x80 | n)
    elif n < 65536:
        out.append(0x80 | 126)
        out.extend(struct.pack("!H", n))
    else:
        out.append(0x80 | 127)
        out.extend(struct.pack("!Q", n))
    out.extend(mask)
    out.extend(b ^ mask[i & 3] for i, b in enumerate(payload))
    sock.sendall(bytes(out))


def _box_play_via_relay(safe_url, title="", artist="", dur=0):
    """Push a play command to the online box via the cloud relay /ops WebSocket."""
    tok = _relay_ops_token()
    if not (RELAY_OPS_URL and tok):
        return False
    parsed = urllib.parse.urlsplit(RELAY_OPS_URL)
    use_ssl = parsed.scheme in ("wss", "https")
    host = parsed.hostname or "127.0.0.1"
    port = parsed.port or (443 if use_ssl else 80)
    path = parsed.path or "/ops"
    if parsed.query:
        path += "?" + parsed.query
    raw = socket.create_connection((host, port), timeout=8)
    sock = raw
    try:
        if use_ssl:
            ctx = ssl.create_default_context()
            ctx.check_hostname = False
            ctx.verify_mode = ssl.CERT_NONE
            sock = ctx.wrap_socket(raw, server_hostname=host)
        sock.settimeout(8)
        ws_key = base64.b64encode(os.urandom(16)).decode("ascii")
        req = (
            f"GET {path} HTTP/1.1\r\n"
            f"Host: {host}:{port}\r\n"
            f"Upgrade: websocket\r\n"
            f"Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {ws_key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n"
            f"Authorization: Bearer {tok}\r\n\r\n"
        ).encode("ascii")
        sock.sendall(req)
        resp = b""
        while b"\r\n\r\n" not in resp:
            chunk = sock.recv(4096)
            if not chunk:
                raise EOFError("ws handshake eof")
            resp += chunk
        status_line = resp.split(b"\r\n", 1)[0].decode("ascii", errors="replace")
        if " 101 " not in status_line:
            _timer_log(f"relay /ops handshake failed: {status_line}")
            return False

        snap_raw = _ws_recv_text(sock)
        if not snap_raw:
            _timer_log("relay /ops closed before snapshot")
            return False
        snap = json.loads(snap_raw)
        boxes = snap.get("boxes") or {}
        def _is_online(rec):
            return isinstance(rec, dict) and bool(rec.get("connected") or rec.get("online"))

        target = RELAY_BOX_ID
        if target:
            rec = boxes.get(target)
            if not _is_online(rec):
                _timer_log(f"relay /ops target box offline: {target}")
                return False
        else:
            for bid, rec in boxes.items():
                if _is_online(rec) and "voice" in str(rec.get("fw", "")).lower():
                    target = bid
                    break
            if not target:
                for bid, rec in boxes.items():
                    if _is_online(rec):
                        target = bid
                        break
            if not target:
                _timer_log("relay /ops no online voice box found")
                return False

        cmd = {
            "cmd": "play",
            "box": target,
            "id": "gw-" + uuid.uuid4().hex[:8],
            "url": safe_url,
        }
        if title:
            cmd["title"] = title
        if artist:
            cmd["artist"] = artist
        if dur and int(dur) > 0:
            cmd["dur"] = int(dur)
        _ws_send_frame(sock, 1, json.dumps(cmd, ensure_ascii=False).encode("utf-8"))
        time.sleep(0.15)
        try:
            _ws_send_frame(sock, 8, b"")
        except Exception:
            pass
        _timer_log(f"relay /ops pushed play to {target}: {safe_url}")
        return True
    except Exception as e:
        _timer_log(f"relay /ops play error: {e!r}")
        return False
    finally:
        try:
            sock.close()
        except Exception:
            pass


def _box_play(url, title="", artist="", dur=0):
    safe_url = _encode_media_url(url)
    clean_title = str(title or "").strip()
    clean_artist = str(artist or "").strip()
    if clean_artist and clean_title.startswith(clean_artist + " - "):
        clean_title = clean_title[len(clean_artist) + 3:].strip()
    elif " - " in clean_title and not clean_artist:
        head, _, tail = clean_title.partition(" - ")
        if head.strip() and tail.strip():
            clean_artist, clean_title = head.strip(), tail.strip()

    # On a public cloud backup gateway (VG_PUBLIC_BASE set), the box sits
    # behind NAT and cannot be reached via LAN IP; push via local cloud relay
    # /ops WebSocket directly.
    if GW_PUBLIC_BASE and RELAY_OPS_URL and _relay_ops_token():
        if _box_play_via_relay(safe_url, title=clean_title, artist=clean_artist, dur=dur):
            return True

    # Keep total request URI well under ESP32 CONFIG_HTTPD_MAX_URI_LEN (256 B)
    def _build_qs(t_str, a_str):
        p = [("url", safe_url)]
        if t_str:
            p.append(("title", t_str))
        if a_str:
            p.append(("artist", a_str))
        if dur and int(dur) > 0:
            p.append(("dur", str(int(dur))))
        return urllib.parse.urlencode(p, quote_via=urllib.parse.quote)

    qs = _build_qs(clean_title, clean_artist)
    while len("/play?" + qs) > 245 and (clean_title or clean_artist):
        if len(clean_title) >= len(clean_artist) and clean_title:
            clean_title = clean_title[:-1]
        elif clean_artist:
            clean_artist = clean_artist[:-1]
        qs = _build_qs(clean_title, clean_artist)

    ip = _last_box_ip[0] or "192.168.31.45"
    bases = [f"https://{ip}", f"http://{ip}"]
    if BOX_HTTPS and BOX_HTTPS not in bases:
        bases.append(BOX_HTTPS)
    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    last_err = None
    for base in bases:
        req = urllib.request.Request(
            base.rstrip("/") + "/play?" + qs,
            headers={"X-Canlink-Provision": "1"})
        try:
            kw = {"context": ctx} if base.startswith("https://") else {}
            with urllib.request.urlopen(req, timeout=8, **kw) as r:
                if r.status == 200:
                    return True
        except urllib.error.HTTPError as e:
            last_err = f"{base} HTTP {e.code}: {e.reason}"
            if e.code == 400:
                # Box is reachable but currently speaking TTS ack ("voice busy")
                _timer_log(f"box /play busy: {last_err}")
                return False
        except Exception as e:
            last_err = f"{base} {e!r}"
    if (not GW_PUBLIC_BASE) and RELAY_OPS_URL and _relay_ops_token():
        if _box_play_via_relay(safe_url, title=clean_title, artist=clean_artist, dur=dur):
            return True
    _timer_log(f"box /play failed: {last_err}")
    return False

def _timer_fire(tid, announce):
    with _timers_lock:
        _timers.pop(tid, None)
    try:
        b64 = tts(announce)
        if not b64:
            _timer_log(f"{tid}: TTS failed, dropped")
            return
        os.makedirs(TIMER_DIR, exist_ok=True)
        with open(os.path.join(TIMER_DIR, tid + ".mp3"), "wb") as f:
            f.write(base64.b64decode(b64))
        url = _active_audio_base() + "/timer-audio/" + tid + ".mp3"
        for attempt in range(12):
            if _box_play(url):
                _timer_log(f"{tid}: announced on attempt {attempt + 1}: {announce}")
                return
            time.sleep(10)
        _timer_log(f"{tid}: box unreachable after retries, dropped")
    except Exception as e:
        _timer_log(f"{tid}: fire exc {e!r}")

def _alarm_announce_text(item):
    c = (item.get("content") or "").strip()
    if item.get("kind") == "timer":
        return f"时间到了，{c}。" if c else "时间到了，你定的计时器响了。"
    t_spoken = _format_bjt_time(int(item["hour"]), int(item["minute"]))
    if c:
        return f"闹钟响了，现在是{t_spoken}，提醒你{c}。"
    return f"闹钟响了，现在是{t_spoken}。"

def _resolve_alarm_ringtone():
    for p in (
        ALARM_RINGTONE_PATH,
        os.path.join(DATA_DIR, "alarm_ringtone.mp3"),
        os.path.join(TIMER_DIR, "alarm_ringtone.mp3"),
    ):
        if p and os.path.isfile(p) and os.path.getsize(p) > 0:
            return p
    return ""

def _alarm_fire_entry(fid, item):
    ringtone = _resolve_alarm_ringtone()
    if ringtone:
        url = _active_audio_base() + "/timer-audio/alarm_ringtone.mp3"
        c = (item.get("content") or "").strip()
        title = f"闹钟·{c}" if c else ("计时器提醒" if item.get("kind") == "timer" else "小噜闹钟")
        artist = _format_bjt_time(int(item["hour"]), int(item["minute"]))
        for attempt in range(12):
            if _box_play(url, title=title, artist=artist, dur=ALARM_RINGTONE_DUR):
                _timer_log(f"{fid}: ringtone playing on attempt {attempt + 1}: {title} ({artist}) via {url}")
                return
            time.sleep(10)
        _timer_log(f"{fid}: box unreachable after retries (ringtone), dropped")
        return
    _timer_fire(fid, _alarm_announce_text(item))

def _alarm_scheduler_loop():
    while True:
        try:
            now_ts = time.time()
            due = []
            with _alarms_lock:
                changed = False
                kept = []
                for it in _alarms:
                    if it["fire_ts"] <= now_ts:
                        due.append(dict(it))
                        if it.get("repeat") == "daily":
                            nxt = _compute_alarm_fire_ts(it["hour"], it["minute"], repeat="daily")
                            if nxt:
                                it["fire_ts"] = nxt
                                kept.append(it)
                        changed = True
                    else:
                        kept.append(it)
                if changed:
                    _alarms[:] = sorted(kept, key=lambda x: x["fire_ts"])
                    _save_alarms_locked()
            for it in due:
                fid = f"{it['id']}_{int(now_ts)}"
                threading.Thread(target=_alarm_fire_entry, args=(fid, it), daemon=True).start()
        except Exception as e:
            _timer_log(f"scheduler exc: {e!r}")
        time.sleep(1.0)

def _ensure_alarm_scheduler():
    if _alarm_sched_started[0]:
        return
    with _alarms_lock:
        if _alarm_sched_started[0]:
            return
        _alarm_sched_started[0] = True
        if os.path.exists(ALARMS_FILE):
            try:
                data = json.load(open(ALARMS_FILE, encoding="utf-8"))
                _alarm_seq[0] = int(data.get("seq", 0) or 0)
                now_ts = time.time()
                loaded = []
                for it in (data.get("alarms") or []):
                    if not isinstance(it, dict) or "fire_ts" not in it:
                        continue
                    if it.get("repeat") == "daily":
                        if float(it["fire_ts"]) <= now_ts:
                            nxt = _compute_alarm_fire_ts(it["hour"], it["minute"], repeat="daily")
                            if nxt:
                                it["fire_ts"] = nxt
                        loaded.append(it)
                    elif float(it["fire_ts"]) >= now_ts - 120:
                        loaded.append(it)
                _alarms[:] = sorted(loaded, key=lambda x: x["fire_ts"])
                if loaded:
                    _last_alarm_id[0] = max(loaded, key=lambda x: x.get("created_at", 0)).get("id", "")
                _save_alarms_locked()
                _timer_log(f"loaded {len(_alarms)} alarm(s) from {ALARMS_FILE}")
            except Exception as e:
                _timer_log(f"load alarms err: {e!r}")
        th = threading.Thread(target=_alarm_scheduler_loop, daemon=True)
        th.start()

def try_handle_alarm(user_text):
    """Handle local countdown timers, fixed/daily alarms, alarm list, and cancel."""
    text = (user_text or "").strip()
    if not text:
        return None
    if _ALARM_CANCEL_RE.search(text):
        return _cancel_alarms_reply(text)
    if _ALARM_LIST_RE.search(text) and not _timer_parse(text):
        return _list_alarms_reply()
    parsed_timer = _timer_parse(text)
    if parsed_timer:
        secs, content = parsed_timer
        item = _add_alarm_entry("timer", time.time() + secs, content=content, duration_s=secs)
        _timer_log(f"{item['id']}: set timer {secs}s content={content!r}")
        if content:
            return f"好的，{_dur_spoken(secs)}后提醒你{content}。"
        return f"好的，{_dur_spoken(secs)}后叫你。"
    parsed_alarm = _alarm_parse(text)
    if parsed_alarm:
        item = _add_alarm_entry(
            "alarm",
            parsed_alarm["fire_ts"],
            hour=parsed_alarm["hour"],
            minute=parsed_alarm["minute"],
            repeat=parsed_alarm["repeat"],
            content=parsed_alarm["content"],
        )
        when = _format_alarm_when(item)
        c = item.get("content") or ""
        _timer_log(f"{item['id']}: set alarm {when} repeat={item['repeat']} content={c!r}")
        if c:
            return f"好的，已定好{when}的闹钟，提醒你{c}。"
        return f"好的，已定好{when}的闹钟。"
    return None

def try_start_timer(user_text):
    return try_handle_alarm(user_text)

def handle_alarm_tool(args):
    """Execute LLM manage_alarm tool call and return spoken confirmation."""
    action = str((args or {}).get("action") or "").strip().lower()
    if action == "list":
        return _list_alarms_reply()
    if action == "cancel":
        return _cancel_alarms_reply(str((args or {}).get("query") or "last"))
    if action == "set_timer":
        try:
            secs = int((args or {}).get("seconds") or 0)
        except Exception:
            secs = 0
        if secs < 3 or secs > 24 * 3600:
            return "倒计时时长需要在三秒到二十四小时之间。"
        content = str((args or {}).get("content") or "").strip()
        item = _add_alarm_entry("timer", time.time() + secs, content=content, duration_s=secs)
        _timer_log(f"{item['id']}: tool set timer {secs}s content={content!r}")
        return f"好的，{_dur_spoken(secs)}后提醒你{content}。" if content else f"好的，{_dur_spoken(secs)}后叫你。"
    if action == "set_alarm":
        try:
            hour = int((args or {}).get("hour"))
            minute = int((args or {}).get("minute") or 0)
        except Exception:
            return "没听清要定几点，请再说一次具体时间。"
        day_offset = (args or {}).get("day_offset")
        if day_offset is not None:
            try:
                day_offset = int(day_offset)
            except Exception:
                day_offset = None
        repeat = str((args or {}).get("repeat") or "once").strip().lower()
        content = str((args or {}).get("content") or "").strip()
        fire_ts = _compute_alarm_fire_ts(hour, minute, day_offset=day_offset, repeat=repeat)
        if fire_ts is None:
            return "这个时间已经过了，请换一个未来的时间。"
        item = _add_alarm_entry("alarm", fire_ts, hour=hour, minute=minute, repeat=repeat, content=content)
        when = _format_alarm_when(item)
        _timer_log(f"{item['id']}: tool set alarm {when} repeat={item['repeat']} content={content!r}")
        return f"好的，已定好{when}的闹钟，提醒你{content}。" if content else f"好的，已定好{when}的闹钟。"
    return "没听懂闹钟操作，你可以直接说定几点闹钟、查闹钟或取消闹钟。"


# ---------------- song request: voice + preset playlist via cloud function ----------------
# Box song requests go through the Tencent cloud function music-fetcher
# (Migu channel): gateway POSTs /fetch {query, artist, name}, gets a short
# play_url, then pushes it to the box LAN /play endpoint (same path timers
# use). This is separate from the phone NetEase route, which stays as-is
# for requests the user routes to the phone.
# Config: VG_MUSIC_FETCHER_URL env or music_fetcher_url in relay.json;
# empty = song requests disabled (fall through to normal chat).
MUSIC_FETCHER_URL = os.environ.get("VG_MUSIC_FETCHER_URL", "").strip()
if not MUSIC_FETCHER_URL:
    for _rp in (
        os.path.join(os.path.dirname(os.path.abspath(__file__)), "relay.json"),
        os.path.join(DATA_DIR, "relay.json"),
    ):
        try:
            with open(_rp, encoding="utf-8") as _rf:
                MUSIC_FETCHER_URL = str(json.load(_rf).get("music_fetcher_url", "")).strip()
            if MUSIC_FETCHER_URL:
                break
        except Exception:
            pass

PRESET_PLAYLIST = [
    {"title": "断桥残雪", "artist": "许嵩"},
    {"title": "素颜", "artist": "许嵩"},
    {"title": "庐州月", "artist": "许嵩"},
    {"title": "稻香", "artist": "周杰伦"},
    {"title": "七里香", "artist": "周杰伦"},
    {"title": "晴天", "artist": "周杰伦"},
]

ARTIST_DEFAULT_SONGS = {
    "林俊杰": ["江南", "修炼爱情", "可惜没如果", "曹操", "她说", "不为谁而作的歌", "醉赤壁"],
    "周杰伦": ["晴天", "青花瓷", "稻香", "七里香", "夜曲", "告白气球", "简单爱"],
    "许嵩": ["断桥残雪", "素颜", "庐州月", "清明雨上", "有何不可", "玫瑰花的葬礼"],
    "邓紫棋": ["泡沫", "光年之外", "喜欢你", "句号", "倒数"],
    "陈奕迅": ["十年", "富士山下", "孤勇者", "好久不见", "K歌之王", "浮夸"],
    "薛之谦": ["演员", "丑八怪", "认真的雪", "绅士", "刚刚好"],
    "毛不易": ["消愁", "像我这样的人", "平凡的一天", "借"],
    "五月天": ["倔强", "突然好想你", "知足", "温柔", "干杯"],
    "张杰": ["这，就是爱", "逆战", "天下", "勿忘心安"],
    "周深": ["大鱼", "起风了", "小美满", "光亮"],
    "王菲": ["红豆", "匆匆那年", "传奇", "如愿"],
    "孙燕姿": ["遇见", "天黑黑", "绿光", "我怀念的"],
    "林宥嘉": ["说谎", "成全", "残酷月光", "兜圈"],
    "李荣浩": ["李白", "模特", "年少有为", "乌梅子酱"],
    "陶喆": ["爱很简单", "就是爱你", "普通朋友", "小镇姑娘"],
    "王力宏": ["唯一", "大城小爱", "你不知道的事", "花田错"],
    "张学友": ["吻别", "一路上有你", "遥远的她", "祝福"],
    "方大同": ["爱爱爱", "特别的人", "春风吹", "三人游"],
    "蔡依林": ["日不落", "说爱你", "倒带", "爱情三十六计"],
    "梁静茹": ["勇气", "暖暖", "可惜不是你", "宁夏"],
}
_last_random_song = [""]

# Descriptive/mood/style phrases should bypass local regex and let the LLM
# play_song tool pick a real song title.
_SONG_MOOD_HINTS = (
    "适合", "推荐", "开心", "快乐", "伤感", "悲伤", "难过", "失恋", "治愈",
    "轻松", "舒缓", "安静", "温柔", "浪漫", "助眠", "睡觉", "催眠", "放松",
    "运动", "跑步", "健身", "开车", "学习", "工作", "下雨", "雨天", "夜晚",
    "深夜", "早晨", "纯音乐", "轻音乐", "钢琴", "吉他", "摇滚", "民谣",
    "流行", "爵士", "古典", "说唱", "电音", "老歌", "新歌", "热门", "抖音",
    "英文", "英语", "粤语", "欧美", "日文", "韩文", "怀旧", "好听", "经典",
    "节奏", "动感", "氛围", "风格", "类型", "最近火", "排行榜",
)

_SONG_RANDOM_ONLY_RE = re.compile(
    r"^(?:(?:请|麻烦|帮我|给我|替我|能不能|可以|我要|我想)\s*)*"
    r"(?:(?:随便|随机|再|换|重新)?\s*(?:放|播放|来|听|点|点歌|点播)\s*(?:一下|一首|首|个|一段|一曲|曲)?\s*(?:歌|歌曲|音乐)|"
    r"(?:随便|随机)\s*(?:放|播放|来|点)\s*(?:一首|首|一曲|曲)|"
    r"(?:换|切)(?:一下|一首|首)?(?:歌|曲)?|下一首(?:歌)?)\s*[。！？.!?]*$"
)

_SONG_REQ_RE = re.compile(
    r"^(?:(?:请|麻烦|帮我|给我|替我|能不能|可以|我要|我想)\s*)*"
    r"(?:(?:随便|随机|再|换|重新)\s*)*"
    r"(?:(?:我想听|想听|播放|点歌|点播)(?:一下|一遍|一首|首|个|一段|一曲|曲)?|"
    r"(?:来|听|点)(?:一首|首|一曲|曲)|"
    r"放(?:一下|一遍|一首|首|一段|一曲|曲|(?![下心假学弃松开在到进出回走过大小慢快着了个这那])))"
    r"\s*(?:《(?P<book>[^》]{1,30})》|(?P<plain>[^，。！？,.!?]{1,30}?))"
    r"(?P<tail>这首歌|的歌曲|的歌|歌曲|歌)?\s*[。！？.!?]*$")

def _pick_random_from(items):
    pool = [x for x in items if x != _last_random_song[0]] or list(items)
    choice = random.choice(pool)
    _last_random_song[0] = choice
    return choice

def _song_parse(user_text):
    """Return (title, artist) if user_text is a direct local song request, else None."""
    text = (user_text or "").strip()
    if not text:
        return None
    if _SONG_RANDOM_ONLY_RE.match(text):
        item = _pick_random_from(PRESET_PLAYLIST)
        return item["title"], item["artist"]
    m = _SONG_REQ_RE.match(text)
    if not m:
        return None
    book = (m.group("book") or "").strip()
    raw_name = book or (m.group("plain") or "").strip()
    tail = m.group("tail") or ""
    name = re.sub(r"^(?:随便|随机|一下|一遍|一首|首|一段|一曲|曲)\s*", "", raw_name).strip()
    if not name or name in ("歌", "歌曲", "音乐", "一首歌", "首", "一首", "一下", "一遍"):
        item = _pick_random_from(PRESET_PLAYLIST)
        return item["title"], item["artist"]
    # Mood/style/recommendation phrases should go to LLM play_song tool
    if (not book) and any(h in name for h in _SONG_MOOD_HINTS):
        return None
    # "放一首林俊杰的歌" -> artist-only request
    if (not book) and tail in ("的歌", "的歌曲") and ("的" not in name) and ("唱的" not in name):
        artist = name
        if artist in ARTIST_DEFAULT_SONGS:
            return _pick_random_from(ARTIST_DEFAULT_SONGS[artist]), artist
        return "", artist
    artist = ""
    for sep in ("唱的", "的"):
        if sep in name:
            head, _, rest = name.partition(sep)
            if head and rest:
                artist, name = head.strip(), rest.strip()
            break
    if (not book) and any(h in name for h in _SONG_MOOD_HINTS):
        return None
    for item in PRESET_PLAYLIST:
        if item["title"] == name:
            artist = artist or item["artist"]
            break
    return name, artist

def _fetch_song_url(title, artist):
    """Ask the cloud function to fetch the song; return (play_url, title, duration)."""
    q = f"{artist} {title}".strip() if (artist and title) else (title or artist)
    body = json.dumps({"query": q, "artist": artist,
                       "name": title}, ensure_ascii=False).encode("utf-8")
    req = urllib.request.Request(MUSIC_FETCHER_URL.rstrip("/") + "/fetch",
                                 data=body,
                                 headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=120) as r:
        out = json.loads(r.read().decode("utf-8"))
    if not out.get("ok"):
        raise RuntimeError(out.get("error") or "fetch failed")
    return out.get("play_url") or out.get("url"), out.get("title") or title or artist, out.get("duration") or 0

_song_proxy_lock = threading.Lock()
_song_proxy_map = {}
_song_proxy_order = []
_song_proxy_seq = [0]

def _register_song_proxy(upstream_url):
    """Map a long upstream song URL to a short LAN proxy URL (<= 45 chars)."""
    encoded = _encode_media_url(upstream_url)
    with _song_proxy_lock:
        _song_proxy_seq[0] += 1
        sid = f"s{_song_proxy_seq[0]}.mp3"
        _song_proxy_map[sid] = encoded
        _song_proxy_order.append(sid)
        while len(_song_proxy_order) > 30:
            old = _song_proxy_order.pop(0)
            _song_proxy_map.pop(old, None)
    return f"{_active_audio_base()}/song-audio/{sid}"

def _song_worker(title, artist):
    t_start = time.time()
    try:
        url, real_title, dur = _fetch_song_url(title, artist)
        if not url:
            _timer_log(f"song fetch returned empty url: {title or artist}")
            return
        play_url = _register_song_proxy(url)
        # Cloud relay /ops push does not return HTTP 400 "voice busy", so wait
        # briefly for the box to finish speaking its TTS ack before pushing.
        if GW_PUBLIC_BASE and RELAY_OPS_URL and _relay_ops_token():
            wait_s = 3.2 - (time.time() - t_start)
            if wait_s > 0:
                time.sleep(wait_s)
        # Box returns HTTP 400 "voice busy" while still speaking the TTS ack;
        # retry rapidly so playback latches right as the ack finishes.
        for attempt in range(35):
            if _box_play(play_url, title=real_title or title, artist=artist, dur=dur):
                _timer_log(f"song playing (attempt {attempt + 1}): {real_title} by {artist} via {play_url}")
                return
            time.sleep(0.4)
        _timer_log(f"song push failed after retries: {title or artist}")
    except Exception as e:
        _timer_log(f"song fetch failed {(title or artist)!r}: {e!r}")

def _start_song_playback(title, artist=""):
    if not MUSIC_FETCHER_URL:
        return "点歌功能还没配置好曲库地址。"
    clean_title = str(title or "").strip().strip("《》")
    clean_artist = str(artist or "").strip()
    if not clean_title and not clean_artist:
        item = _pick_random_from(PRESET_PLAYLIST)
        clean_title, clean_artist = item["title"], item["artist"]
    th = threading.Thread(target=_song_worker, args=(clean_title, clean_artist), daemon=True)
    th.start()
    if clean_title:
        return f"好的，给你放{clean_artist + '的' if clean_artist else ''}《{clean_title}》，稍等一下。"
    return f"好的，给你放一首{clean_artist}的歌，稍等一下。"

def try_song_request(user_text):
    """Start a song request if user_text asks for one; return ack text."""
    if not MUSIC_FETCHER_URL:
        return None
    parsed = _song_parse(user_text)
    if not parsed:
        return None
    title, artist = parsed
    return _start_song_playback(title, artist)

def local_clock_reply(user_text):
    """Only direct clock questions. Preserve reminders, time zones and other requests."""
    query = re.sub(r"[\s，。？！、,.!?]", "", user_text or "")
    if not re.fullmatch(
        r"(?:请问|告诉我|帮我看(?:一下|看)|你知道)?(?:现在|此刻)?"
        r"(?:北京时间(?:是)?|是北京时间|是)?"
        r"(?:几点(?:钟|几分)?|什么时间|多少点)(?:了)?(?:吗|呢|啊|呀)?", query
    ):
        return None
    now = time.gmtime(time.time() + 8 * 3600)
    minute = f"{now.tm_min:02d}分" if now.tm_min else "整"
    return f"现在是北京时间{now.tm_hour}点{minute}。"


def ask_smart(history, user_text):
    """主流做法：模型自己决定直答、联网搜、还是转交小miu（工具调用）。"""
    clock = local_clock_reply(user_text)
    if clock:
        return clock, "clock"
    _timer_ack = try_start_timer(user_text)
    if _timer_ack is not None:
        return _timer_ack, "timer"
    _song_ack = try_song_request(user_text)
    if _song_ack is not None:
        return _song_ack, "song"
    msgs = [{"role": "system", "content": SYSTEM_SMART}]
    for h in history[-10:]:
        if h.get("role") in ("user", "assistant") and h.get("content"):
            msgs.append({"role": h["role"], "content": str(h["content"])[:500]})
    msgs.append({"role": "user", "content": user_text})
    lane = "chat"
    for _ in range(3):
        data = ds_chat(msgs, TOOLS)
        msg = data["choices"][0]["message"]
        calls = msg.get("tool_calls") or []
        if not calls:
            text_out = (msg.get("content") or "").strip()
            if _looks_cant_do(text_out):
                print("force miu: model declined", flush=True)
                return _force_miu(history, user_text)
            return text_out, lane
        msgs.append(msg)
        for call in calls:
            name = (call.get("function") or {}).get("name")
            try:
                args = json.loads((call.get("function") or {}).get("arguments") or "{}")
            except Exception:
                args = {}
            if name == "ask_miu":
                return _relay_answer(history, args.get("request") or user_text)
            elif name == "play_song":
                ack = _start_song_playback(args.get("title") or "", args.get("artist") or "")
                return ack, "song"
            elif name == "manage_alarm":
                ack = handle_alarm_tool(args)
                return ack, "timer"
            elif name == "web_search":
                lane = "web"
                try:
                    ctx = tavily_search(args.get("query") or user_text)
                except Exception as e:
                    print("tavily exc:", repr(e), flush=True)
                    ctx = ""
                msgs.append({"role": "tool", "tool_call_id": call.get("id", ""),
                             "content": ctx or "没搜到结果。"})
            else:
                msgs.append({"role": "tool", "tool_call_id": call.get("id", ""),
                             "content": "未知工具。"})
    data = ds_chat(msgs)
    text_out = (data["choices"][0]["message"].get("content") or "").strip()
    if _looks_cant_do(text_out):
        print("force miu: model declined post-tools", flush=True)
        return _force_miu(history, user_text)
    return text_out, lane

# --- First-chunk-priority SentenceSplitter & streaming LLM -> TTS pipeline ---

_STRONG_END = set("。！？!?；;\n…")
_FIRST_SOFT_END = set("，,、：:")
_NEXT_SOFT_END = set("，,：:")
_TRAIL_CLOSERS = set("”’\"'）)】》")
_NON_SPEECH_RE = re.compile(r"[*#`>\[\]()\s，,。！？!?；;：:、…—\-~～\"“”'‘’（）【】《》]+")
_CLAUSE_BREAK_BEFORE = (
    "主要是", "是因为", "所以", "因此", "而且", "但是", "不过", "然后",
    "同时", "以及", "从而", "因为", "如果", "虽然", "并且", "或者",
    "更容易", "最容易", "就会", "就能", "可以", "能够",
)
_PARTICLE_BREAK_AFTER = set("的了呢吧啊时")
_NO_SPLIT_PARTICLE_PAIRS = {
    "目的", "的确", "有的", "别的", "了解", "为了", "除了",
    "同时", "有时", "平时", "暂时", "及时", "随时", "按时", "顿时", "小时",
}

def _speech_len(text):
    if not text:
        return 0
    return len(_NON_SPEECH_RE.sub("", text))

def _has_speech(text):
    return _speech_len(text) > 0

def _is_ascii_alnum(ch):
    return ("0" <= ch <= "9") or ("A" <= ch <= "Z") or ("a" <= ch <= "z")

class SentenceSplitter:
    """First-chunk-priority incremental splitter:
    - Chunk 0 (emitted == 0): splits eagerly on short sub-clauses (comma, pause mark '、', colon)
      with min/max speech-length guardrails (3..8/16 speech chars) so TTS gets a very short
      first segment without chopping 1-2 char fragments or splitting inside words.
    - Subsequent chunks (emitted >= 1): restores full-sentence splitting on strong sentence-end
      punctuation (with a 42-speech-char fallback guardrail for extraordinarily long run-on sentences).
    """
    def __init__(self, first_clause_min=3, first_clause_max=8, first_hard_max=16, next_clause_min=42):
        self.first_clause_min = first_clause_min
        self.first_clause_max = first_clause_max
        self.first_hard_max = first_hard_max
        self.next_clause_min = next_clause_min
        self.buf = ""
        self.emitted = 0

    def push(self, piece):
        if not piece:
            return []
        self.buf += piece
        return self._drain(final=False)

    def finish(self):
        return self._drain(final=True)

    def _find_long_first_clause_split(self):
        """Find a prosody-safe split index when chunk 0 exceeds first_clause_max without punctuation."""
        n = len(self.buf)
        speech_counts = [0] * (n + 1)
        cnt = 0
        for idx, ch in enumerate(self.buf):
            if not _NON_SPEECH_RE.fullmatch(ch):
                cnt += 1
            speech_counts[idx + 1] = cnt
        if cnt < self.first_clause_max:
            return -1

        # 1) Prefer splitting right before a conjunction / causal connector once >= 5 speech chars precede it
        best_kw = -1
        for i in range(1, n):
            pre_s = speech_counts[i]
            if pre_s < 5:
                continue
            if pre_s > self.first_hard_max:
                break
            rem = self.buf[i:]
            for kw in _CLAUSE_BREAK_BEFORE:
                if rem.startswith(kw):
                    best_kw = i
                    break
            if best_kw > 0 and pre_s >= 6:
                return best_kw
        if best_kw > 0:
            return best_kw

        # 2) Look backwards in [6..14] speech chars for a natural particle/temporal boundary ('的','时','了', etc.)
        for i in range(n - 2, 1, -1):
            pre_s = speech_counts[i]
            if pre_s > 14:
                continue
            if pre_s < 6:
                break
            prev_ch = self.buf[i - 1]
            cur_ch = self.buf[i]
            if prev_ch == " " and not (i >= 2 and self.buf[i - 2] in ".、"):
                return i
            if prev_ch in _PARTICLE_BREAK_AFTER:
                pair_prev = (self.buf[i - 2] + prev_ch) if i >= 2 else ""
                pair_next = prev_ch + cur_ch
                if pair_prev not in _NO_SPLIT_PARTICLE_PAIRS and pair_next not in _NO_SPLIT_PARTICLE_PAIRS:
                    return i

        if cnt < self.first_hard_max:
            return -1

        # 3) Hard ceiling (18 speech chars without any punctuation/connector/particle): split around 15 chars
        for i in range(1, n):
            if speech_counts[i] >= 15:
                if not (_is_ascii_alnum(self.buf[i - 1]) and _is_ascii_alnum(self.buf[i])):
                    return i
        return -1

    def _drain(self, final=False):
        out = []
        while self.buf:
            split_at = -1
            n = len(self.buf)
            for i, ch in enumerate(self.buf):
                is_strong = ch in _STRONG_END
                if not is_strong and ch == ".":
                    if i + 1 >= n and not final:
                        break
                    prev_d = i > 0 and self.buf[i - 1].isdigit()
                    next_d = i + 1 < n and self.buf[i + 1].isdigit()
                    # Protect decimals (18.5) and numbered list prefixes (1. xxx)
                    if prev_d and (next_d or i <= 2 or not self.buf[i - 2].isalnum()):
                        is_strong = False
                    elif not (prev_d and next_d) and i >= 3:
                        is_strong = True
                if is_strong:
                    j = i + 1
                    while j < n and self.buf[j] in _TRAIL_CLOSERS:
                        j += 1
                    cand = self.buf[:j]
                    if _has_speech(cand):
                        split_at = j
                        break
                elif self.emitted == 0 and ch in _FIRST_SOFT_END:
                    cand = self.buf[:i + 1]
                    if _speech_len(cand) >= self.first_clause_min:
                        split_at = i + 1
                        break
                elif self.emitted > 0 and ch in _NEXT_SOFT_END:
                    cand = self.buf[:i + 1]
                    if _speech_len(cand) >= self.next_clause_min:
                        split_at = i + 1
                        break

            if split_at < 0 and self.emitted == 0 and not final:
                split_at = self._find_long_first_clause_split()

            if split_at > 0:
                seg = self.buf[:split_at].strip()
                self.buf = self.buf[split_at:].lstrip()
                if _has_speech(seg):
                    out.append(seg)
                    self.emitted += 1
                continue
            break
        if final and self.buf:
            rem = self.buf.strip()
            self.buf = ""
            if _has_speech(rem):
                out.append(rem)
                self.emitted += 1
            elif rem and out:
                out[-1] += rem
        return out

def split_sentences(text):
    sp = SentenceSplitter()
    sents = sp.push(text or "")
    sents.extend(sp.finish())
    return sents

def ask_smart_stream(history, user_text, emit_sentence, prewarm_fn=None):
    """Streaming ask_smart: pipes DeepSeek SSE tokens into SentenceSplitter while
    strictly preserving tool_calls (web/miu) and CANT_DO_MARKERS -> miu-forced
    with three-tier lookahead refusal protection + speculative background TTS."""
    clock = local_clock_reply(user_text)
    if clock:
        emit_sentence(clock, "clock")
        return clock, "clock"
    msgs = [{"role": "system", "content": SYSTEM_SMART}]
    for h in history[-10:]:
        if h.get("role") in ("user", "assistant") and h.get("content"):
            msgs.append({"role": h["role"], "content": str(h["content"])[:500]})
    msgs.append({"role": "user", "content": user_text})
    _timer_ack = try_start_timer(user_text)
    if _timer_ack is not None:
        emit_sentence(_timer_ack, "timer")
        return _timer_ack, "timer"
    _song_ack = try_song_request(user_text)
    if _song_ack is not None:
        emit_sentence(_song_ack, "song")
        return _song_ack, "song"
    lane = "chat"
    high_risk_user = any(k in (user_text or "") for k in _HIGH_RISK_USER_HINTS)
    # P0-3: low-risk chat clears the first staged sentence after 5 speech chars
    # (was 8); high-risk requests keep the stricter 22-char refusal lookahead.
    lookahead_need = 22 if high_risk_user else 5

    def _run_round(tools_arg):
        splitter = SentenceSplitter()
        acc = []
        staged = []
        first_delta = [True]
        state = {
            "emitted": 0,
            "hold": False,
            "declined": False,
            "cleared": False,
            "first_cut_slen": None,
        }

        def _on_delta(piece, has_tools):
            if first_delta[0]:
                first_delta[0] = False
                print(f"ask llm first_token {time.time():.3f}", flush=True)
            acc.append(piece)
            if has_tools:
                return False
            so_far = "".join(acc)
            if _looks_cant_do(so_far):
                state["declined"] = True
                return True
            if not state["cleared"] and _maybe_cant_do(so_far):
                state["hold"] = True

            new_segs = splitter.push(piece)
            for s in new_segs:
                if state["cleared"]:
                    emit_sentence(s, lane)
                    state["emitted"] += 1
                else:
                    staged.append(s)
                    if state["first_cut_slen"] is None:
                        state["first_cut_slen"] = _speech_len(s)
                    if not state["hold"] and not high_risk_user and prewarm_fn is not None and len(staged) == 1:
                        prewarm_fn(s)

            if staged and not state["hold"] and not state["cleared"]:
                cur_slen = _speech_len(so_far)
                cut_slen = state["first_cut_slen"] or 0
                if cur_slen - cut_slen >= lookahead_need:
                    state["cleared"] = True
                    while staged:
                        seg = staged.pop(0)
                        emit_sentence(seg, lane)
                        state["emitted"] += 1
            return False

        msg = ds_chat_stream(msgs, tools_arg, on_delta=_on_delta)
        return msg, splitter, staged, state

    def _finalize_round(text_out, splitter, staged, state):
        while staged:
            seg = staged.pop(0)
            emit_sentence(seg, lane)
            state["emitted"] += 1
        for s in splitter.finish():
            emit_sentence(s, lane)
            state["emitted"] += 1
        if state["emitted"] == 0 and text_out:
            for s in split_sentences(text_out):
                emit_sentence(s, lane)
                state["emitted"] += 1

    for _ in range(3):
        msg, splitter, staged, state = _run_round(TOOLS)
        calls = msg.get("tool_calls") or []
        if not calls:
            text_out = (msg.get("content") or "").strip()
            if state["declined"] or _looks_cant_do(text_out):
                print("force miu: model declined", flush=True)
                staged.clear()
                reply, forced_lane = _force_miu(history, user_text)
                for s in split_sentences(reply):
                    emit_sentence(s, forced_lane, reset=(state["emitted"] > 0))
                    state["emitted"] = 0
                return reply, forced_lane
            _finalize_round(text_out, splitter, staged, state)
            return text_out, lane

        msgs.append(msg)
        for call in calls:
            name = (call.get("function") or {}).get("name")
            try:
                args = json.loads((call.get("function") or {}).get("arguments") or "{}")
            except Exception:
                args = {}
            if name == "ask_miu":
                reply, miu_lane = _relay_answer(history, args.get("request") or user_text)
                for s in split_sentences(reply):
                    emit_sentence(s, miu_lane)
                return reply, miu_lane
            elif name == "play_song":
                ack = _start_song_playback(args.get("title") or "", args.get("artist") or "")
                emit_sentence(ack, "song")
                return ack, "song"
            elif name == "manage_alarm":
                ack = handle_alarm_tool(args)
                emit_sentence(ack, "timer")
                return ack, "timer"
            elif name == "web_search":
                lane = "web"
                try:
                    ctx = tavily_search(args.get("query") or user_text)
                except Exception as e:
                    print("tavily exc:", repr(e), flush=True)
                    ctx = ""
                msgs.append({"role": "tool", "tool_call_id": call.get("id", ""),
                             "content": ctx or "没搜到结果。"})
            else:
                msgs.append({"role": "tool", "tool_call_id": call.get("id", ""),
                             "content": "未知工具。"})

    msg, splitter, staged, state = _run_round(None)
    text_out = (msg.get("content") or "").strip()
    if state["declined"] or _looks_cant_do(text_out):
        print("force miu: model declined post-tools", flush=True)
        staged.clear()
        reply, forced_lane = _force_miu(history, user_text)
        for s in split_sentences(reply):
            emit_sentence(s, forced_lane, reset=(state["emitted"] > 0))
            state["emitted"] = 0
        return reply, forced_lane
    _finalize_round(text_out, splitter, staged, state)
    return text_out, lane


def gh_api(method, path, obj=None):
    data = json.dumps(obj).encode() if obj is not None else None
    req = urllib.request.Request("https://api.github.com" + path, data=data, method=method,
        headers={"Authorization": "Bearer " + GH_TOKEN,
                 "Accept": "application/vnd.github+json",
                 "Content-Type": "application/json",
                 "User-Agent": "voice-gateway"})
    with urllib.request.urlopen(req, timeout=15) as r:
        return json.load(r)

def ask_miu(history, user_text, wait_s=180):
    # 把问题发到 voice-relay 转接帖叫醒 lulu，等她的回复评论，再朗读。（2026-12-31 大王版，原 AI_Corp 叫醒小miu）
    if not (RELAY_ISSUE and GH_TOKEN):
        return None
    turn = uuid.uuid4().hex[:8]
    hist = ""
    if history:
        lines = []
        for h in history[-4:]:
            who = "大王" if h.get("role") == "user" else "盒子"
            lines.append("%s：%s" % (who, str(h.get("content", ""))[:60]))
        if lines:
            hist = "\n刚才的对话：\n" + "\n".join(lines)
    body = ("/lulu 【语音转接】turn=%s\n大王问：%s%s\n"
            "请用一两句口语短句回答，不要用 Markdown、列表或链接，回答会被语音朗读。"
            "回复方法：在本帖发一条新评论，第一行写【语音回复】turn=%s，第二行起写回答正文。"
            "只回答问题本身，不要提转接过程。" % (turn, user_text, hist, turn))
    base = "/repos/%s/issues/%d/comments" % (RELAY_REPO, RELAY_ISSUE)
    q = gh_api("POST", base, {"body": body})
    qid = q.get("id")
    marker = "【语音回复】turn=" + turn
    deadline = time.time() + wait_s
    while time.time() < deadline:
        time.sleep(5)
        try:
            comments = gh_api("GET", base + "?per_page=100")
        except Exception:
            continue
        for c in comments:
            if c.get("id") == qid:
                continue
            b = c.get("body") or ""
            if marker in b:
                ans = b.split(marker, 1)[1].strip()
                if ans:
                    return ans[:300]
    return None

# --- In-process async edge-tts engine with hot WebSocket session pool & subprocess fallback ---

_TTS_LOOP = None
_TTS_SEM = None
_TTS_WS_POOL = None
_TTS_INIT_LOCK = threading.Lock()
_TTS_CONCURRENCY = 3
_TTS_POOL = concurrent.futures.ThreadPoolExecutor(max_workers=_TTS_CONCURRENCY)
# P0-2: Edge returns MP3 progressively. Forward roughly 0.27 s of audio
# (48 kbit/s -> ~1.6 KB) as soon as it arrives, then keep every later Edge
# piece at a bounded NDJSON line size.
_EDGE_AUDIO_PIECE = 2048
_TTS_FIRST_BLOCK_BYTES = int(os.environ.get("VG_TTS_FIRST_BLOCK_BYTES", "1600"))

_SPEECH_CONFIG_BODY = (
    "Content-Type:application/json; charset=utf-8\r\n"
    "Path:speech.config\r\n\r\n"
    '{"context":{"synthesis":{"audio":{"metadataoptions":{'
    '"sentenceBoundaryEnabled":"false","wordBoundaryEnabled":"false"'
    '},"outputFormat":"audio-24khz-48kbitrate-mono-mp3"}}}}\r\n'
)


class _EdgeHotWSPool:
    """Maintains pre-warmed, multi-turn reusable Edge TTS WebSocket sessions on _TTS_LOOP."""
    MAX_IDLE = 2
    IDLE_TTL_S = 50.0
    MAX_AGE_S = 240.0
    MAX_TURNS = 36

    def __init__(self, voice):
        self.voice = voice
        self.tc = _EdgeTTSConfig(voice, "+0%", "+0%", "+0Hz", "SentenceBoundary") if _EDGE_FAST_OK else None
        self._session = None
        self._idle = []  # LIFO of dict(ws, created, last_used, turns, last_ms)
        self._in_use = 0
        self._warming = 0
        self._cond = None

    def _get_cond(self):
        if self._cond is None:
            self._cond = asyncio.Condition()
        return self._cond

    async def _ensure_session(self):
        if self._session is None or self._session.closed:
            connector = aiohttp.TCPConnector(
                ssl=_EDGE_SSL_CTX,
                limit=8,
                ttl_dns_cache=600,
                enable_cleanup_closed=True,
            )
            timeout = aiohttp.ClientTimeout(total=None, connect=6, sock_connect=6, sock_read=10)
            self._session = aiohttp.ClientSession(connector=connector, trust_env=True, timeout=timeout)
        return self._session

    async def _close_entry(self, entry):
        if not entry:
            return
        ws = entry.get("ws")
        if ws is not None and not ws.closed:
            try:
                await ws.close()
            except Exception:
                pass

    async def _connect_ws_once(self):
        sess = await self._ensure_session()
        url = (
            f"{_EDGE_WSS_URL}&ConnectionId={_edge_cid()}"
            f"&Sec-MS-GEC={_EDGE_DRM.generate_sec_ms_gec()}"
            f"&Sec-MS-GEC-Version={_EDGE_GEC_VER}"
        )
        ws_kwargs = dict(
            compress=15,
            headers=_EDGE_DRM.headers_with_muid(_EDGE_WSS_HEADERS),
            ssl=_EDGE_SSL_CTX,
            heartbeat=20.0,
        )
        if TTS_PROXY:
            ws_kwargs["proxy"] = TTS_PROXY
        try:
            ws = await sess.ws_connect(url, **ws_kwargs)
        except Exception:
            if not TTS_PROXY:
                raise
            ws_kwargs.pop("proxy", None)
            ws = await sess.ws_connect(url, **ws_kwargs)
        await ws.send_str(f"X-Timestamp:{_edge_date()}\r\n" + _SPEECH_CONFIG_BODY)
        now = time.monotonic()
        return {"ws": ws, "created": now, "last_used": now, "turns": 0, "last_ms": 999.0}

    async def _open_entry(self, warm_turn=False):
        try:
            entry = await self._connect_ws_once()
        except aiohttp.ClientResponseError as e:
            if e.status == 403:
                _EDGE_DRM.handle_client_response_error(e)
                entry = await self._connect_ws_once()
            else:
                raise
        if warm_turn:
            try:
                await self._run_turn(entry, "嗯。")
            except Exception:
                await self._close_entry(entry)
                raise
        return entry

    def _is_fresh(self, entry, now):
        ws = entry.get("ws")
        if ws is None or ws.closed:
            return False
        if (now - entry["last_used"]) >= self.IDLE_TTL_S:
            return False
        if (now - entry["created"]) >= self.MAX_AGE_S:
            return False
        if entry["turns"] >= self.MAX_TURNS:
            return False
        return True

    async def _checkout_hot(self, wait_warming_s=0.25):
        deadline = time.monotonic() + max(0.0, wait_warming_s)
        while True:
            now = time.monotonic()
            while self._idle:
                entry = self._idle.pop()
                if self._is_fresh(entry, now):
                    self._in_use += 1
                    return entry
                asyncio.create_task(self._close_entry(entry))
            rem = deadline - time.monotonic()
            if self._warming <= 0 or rem <= 0.005:
                return None
            cond = self._get_cond()
            try:
                async with cond:
                    if not self._idle and self._warming > 0:
                        await asyncio.wait_for(cond.wait(), timeout=rem)
            except asyncio.TimeoutError:
                return None

    async def _notify_idle(self):
        cond = self._get_cond()
        async with cond:
            cond.notify_all()

    def _checkin(self, entry):
        now = time.monotonic()
        # Retire anomalously slow backend nodes (>950ms on short turns) so pool stays on fast nodes
        too_slow = entry.get("turns", 0) >= 2 and entry.get("last_ms", 0.0) > 950.0
        if not too_slow and self._is_fresh(entry, now) and len(self._idle) < self.MAX_IDLE:
            self._idle.append(entry)
            # Keep warmest & fastest-responding sessions at top of LIFO stack
            self._idle.sort(key=lambda e: (e["turns"] > 0, -e.get("last_ms", 500.0)))
            asyncio.create_task(self._notify_idle())
        else:
            asyncio.create_task(self._close_entry(entry))

    async def _warm_one_bg(self, warm_turn=True):
        try:
            entry = await self._open_entry(warm_turn=warm_turn)
            self._checkin(entry)
        except Exception:
            pass
        finally:
            self._warming = max(0, self._warming - 1)
            asyncio.create_task(self._notify_idle())

    def ensure_warm(self, target=None, warm_turn=True):
        if target is None:
            target = self.MAX_IDLE
        now = time.monotonic()
        stale = []
        fresh = []
        for e in self._idle:
            if self._is_fresh(e, now):
                fresh.append(e)
            else:
                stale.append(e)
        self._idle = fresh
        for e in stale:
            asyncio.create_task(self._close_entry(e))
        active_total = len(self._idle) + self._in_use + self._warming
        need = target - active_total
        for _ in range(max(0, need)):
            self._warming += 1
            asyncio.create_task(self._warm_one_bg(warm_turn=warm_turn))

    async def _run_turn(self, entry, text, on_audio=None, first_block_bytes=0):
        t0 = time.monotonic()
        ws = entry["ws"]
        escaped = _edge_escape(_edge_clean_chars(text))
        frame = _edge_ssml_frame(_edge_cid(), _edge_date(), _edge_mkssml(self.tc, escaped))
        await ws.send_str(frame)
        buf = bytearray()
        pending = bytearray()
        sent_bytes = 0
        first_audio_ms = None

        def _emit_piece(piece):
            nonlocal sent_bytes, first_audio_ms
            if not piece:
                return
            if first_audio_ms is None:
                first_audio_ms = (time.monotonic() - t0) * 1000.0
            sent_bytes += len(piece)
            on_audio(piece)

        def _emit_audio(data):
            off = 0
            while off < len(data):
                _emit_piece(data[off:off + _EDGE_AUDIO_PIECE])
                off += _EDGE_AUDIO_PIECE

        while True:
            received = await asyncio.wait_for(ws.receive(), timeout=8.0)
            if received.type == aiohttp.WSMsgType.TEXT:
                enc = received.data.encode("utf-8")
                sep = enc.find(b"\r\n\r\n")
                if sep > 0:
                    params, _ = _edge_parse_hdr(enc, sep)
                    if params.get(b"Path") == b"turn.end":
                        break
            elif received.type == aiohttp.WSMsgType.BINARY:
                raw = received.data
                if len(raw) >= 2:
                    hlen = int.from_bytes(raw[:2], "big")
                    if hlen <= len(raw):
                        params, audio_part = _edge_parse_hdr(raw, hlen)
                        if params.get(b"Path") == b"audio" and params.get(b"Content-Type") == b"audio/mpeg":
                            if on_audio is None:
                                buf.extend(audio_part)
                            elif sent_bytes == 0 and first_block_bytes > 0:
                                pending.extend(audio_part)
                                if len(pending) >= first_block_bytes:
                                    _emit_audio(bytes(pending))
                                    pending.clear()
                            else:
                                _emit_audio(audio_part)
            elif received.type in (aiohttp.WSMsgType.CLOSE, aiohttp.WSMsgType.CLOSED, aiohttp.WSMsgType.ERROR):
                raise RuntimeError(f"edge ws closed ({received.type})")
        if on_audio is not None:
            if pending:
                _emit_audio(bytes(pending))
            if sent_bytes == 0:
                raise RuntimeError("edge ws turn returned empty audio")
            audio_out = sent_bytes
        else:
            if not buf:
                raise RuntimeError("edge ws turn returned empty audio")
            audio_out = bytes(buf)
        now = time.monotonic()
        dt_ms = (now - t0) * 1000.0
        # Normalize per-10-char latency so longer sentences don't penalize a fast socket
        norm_ms = dt_ms / max(1.0, len(text) / 10.0)
        entry["last_used"] = now
        entry["last_ms"] = norm_ms
        entry["turns"] += 1
        if first_audio_ms is not None:
            entry["first_audio_ms"] = first_audio_ms
        return audio_out

    async def _checkout_and_run(self, clean_text, on_audio=None, first_block_bytes=0):
        """Run one TTS turn, preferring a hot WebSocket; return bytes or stream via callback."""
        if len(clean_text.encode("utf-8")) <= 3600:
            entry = await self._checkout_hot()
            if entry is not None:
                try:
                    out = await self._run_turn(entry, clean_text, on_audio, first_block_bytes)
                    self._in_use = max(0, self._in_use - 1)
                    self._checkin(entry)
                    self.ensure_warm(warm_turn=False)
                    return out
                except Exception:
                    self._in_use = max(0, self._in_use - 1)
                    await self._close_entry(entry)
                    self.ensure_warm(warm_turn=False)
            self._in_use += 1
            fresh_entry = None
            try:
                fresh_entry = await self._open_entry(warm_turn=False)
                out = await self._run_turn(fresh_entry, clean_text, on_audio, first_block_bytes)
                self._in_use = max(0, self._in_use - 1)
                self._checkin(fresh_entry)
                self.ensure_warm(warm_turn=False)
                return out
            except Exception:
                self._in_use = max(0, self._in_use - 1)
                if fresh_entry is not None:
                    await self._close_entry(fresh_entry)
                self.ensure_warm(warm_turn=False)
                raise

        # Long text fallback via standard edge_tts.Communicate
        if on_audio is None:
            buf = bytearray()
            comm = edge_tts.Communicate(clean_text, self.voice)
            async for ch in comm.stream():
                if ch.get("type") == "audio" and ch.get("data"):
                    buf.extend(ch["data"])
            return bytes(buf)
        sent = 0
        pending = bytearray()
        comm = edge_tts.Communicate(clean_text, self.voice)
        async for ch in comm.stream():
            if ch.get("type") == "audio" and ch.get("data"):
                data = ch["data"]
                if sent == 0 and first_block_bytes > 0:
                    pending.extend(data)
                    if len(pending) >= first_block_bytes:
                        for off in range(0, len(pending), _EDGE_AUDIO_PIECE):
                            on_audio(bytes(pending[off:off + _EDGE_AUDIO_PIECE]))
                        sent += len(pending)
                        pending.clear()
                else:
                    for off in range(0, len(data), _EDGE_AUDIO_PIECE):
                        on_audio(bytes(data[off:off + _EDGE_AUDIO_PIECE]))
                    sent += len(data)
        if pending:
            for off in range(0, len(pending), _EDGE_AUDIO_PIECE):
                on_audio(bytes(pending[off:off + _EDGE_AUDIO_PIECE]))
            sent += len(pending)
        if sent == 0:
            raise RuntimeError("edge communicate returned empty audio")
        return sent

    async def synthesize(self, clean_text):
        return await self._checkout_and_run(clean_text)

    async def synthesize_stream(self, clean_text, on_audio, first_block_bytes=0):
        return await self._checkout_and_run(clean_text, on_audio, first_block_bytes)



def _ensure_tts_loop():
    global _TTS_LOOP, _TTS_SEM, _TTS_WS_POOL
    if _TTS_LOOP is not None:
        return _TTS_LOOP
    with _TTS_INIT_LOCK:
        if _TTS_LOOP is not None:
            return _TTS_LOOP
        ready = threading.Event()
        holder = {}
        def _runner():
            loop = asyncio.new_event_loop()
            asyncio.set_event_loop(loop)
            holder["loop"] = loop
            holder["sem"] = asyncio.Semaphore(_TTS_CONCURRENCY)
            holder["pool"] = _EdgeHotWSPool(VOICE) if _EDGE_FAST_OK else None
            ready.set()
            loop.run_forever()
        t = threading.Thread(target=_runner, name="edge-tts-loop", daemon=True)
        t.start()
        ready.wait(timeout=5)
        _TTS_LOOP = holder["loop"]
        _TTS_SEM = holder["sem"]
        _TTS_WS_POOL = holder["pool"]
        return _TTS_LOOP

def ensure_tts_warm_async(warm_turn=False):
    """Non-blocking trigger to pre-warm Edge TTS WebSocket sessions in the background."""
    if not _EDGE_FAST_OK or tts is not _DEFAULT_TTS:
        return
    try:
        loop = _ensure_tts_loop()
        if _TTS_WS_POOL is not None:
            loop.call_soon_threadsafe(_TTS_WS_POOL.ensure_warm, _EdgeHotWSPool.MAX_IDLE, warm_turn)
    except Exception:
        pass

def warmup_backends_async():
    """Startup background pre-warm for both Edge TTS hot WS sessions and DeepSeek TLS + prefix cache."""
    print(f"edge_tts fast hot-ws pool: {_EDGE_FAST_OK} proxy={bool(TTS_PROXY)}", flush=True)
    ensure_tts_warm_async(warm_turn=False)
    threading.Thread(target=_prewarm_ds_conn, args=(True,), name="ds-tls-prewarm", daemon=True).start()

def _make_edge_communicate(clean, voice):
    try:
        return edge_tts.Communicate(
            clean, voice, proxy=TTS_PROXY, connect_timeout=6, receive_timeout=12, max_retries=1, retry_delay=0.3
        )
    except TypeError:
        return edge_tts.Communicate(clean, voice, proxy=TTS_PROXY) if TTS_PROXY else edge_tts.Communicate(clean, voice)

def _tts_subprocess_b64(clean):
    fd, mp3 = tempfile.mkstemp(suffix=".mp3")
    os.close(fd)
    try:
        # Windows embeddable python (python311._pth) ignores PYTHONPATH, so inject pylibs via -c.
        py_code = (
            "import sys, runpy; "
            f"sys.path.insert(0, {PYLIBS_DIR!r}); "
            "sys.argv = ['edge_tts', '--voice', sys.argv[1], '--text', sys.argv[2], '--write-media', sys.argv[3]]; "
            "runpy.run_module('edge_tts', run_name='__main__')"
        )
        p = subprocess.run([sys.executable, "-c", py_code, VOICE, clean, mp3],
                           capture_output=True, timeout=18)
        if p.returncode != 0 or os.path.getsize(mp3) == 0:
            print("TTS fail:", p.stderr.decode(errors="replace")[-300:], flush=True)
            return ""
        return base64.b64encode(open(mp3, "rb").read()).decode()
    except Exception as e:
        print("TTS exc:", e, flush=True)
        return ""
    finally:
        try:
            os.unlink(mp3)
        except OSError:
            pass

def tts(text):
    clean = re.sub(r"[*#`>\[\]()]", "", text or "").strip()
    if not clean or not _has_speech(clean):
        return ""
    if edge_tts is not None:
        try:
            loop = _ensure_tts_loop()
            async def _synth():
                async with _TTS_SEM:
                    if _TTS_WS_POOL is not None:
                        try:
                            return await _TTS_WS_POOL.synthesize(clean)
                        except Exception as pool_e:
                            print("hot-ws TTS retry via Communicate:", repr(pool_e), flush=True)
                    buf = bytearray()
                    comm = _make_edge_communicate(clean, VOICE)
                    async for ch in comm.stream():
                        if ch.get("type") == "audio" and ch.get("data"):
                            buf.extend(ch["data"])
                    return bytes(buf)
            fut = asyncio.run_coroutine_threadsafe(_synth(), loop)
            mp3_bytes = fut.result(timeout=20)
            if mp3_bytes:
                return base64.b64encode(mp3_bytes).decode()
        except Exception as e:
            print("inproc TTS fallback:", repr(e), flush=True)
    return _tts_subprocess_b64(clean)

_DEFAULT_TTS = tts

def tts_stream(text, on_audio, first_block_bytes=None):
    """Synthesize one segment and invoke on_audio(piece) as Edge emits MP3.
    Returns total bytes sent. Falls back to Communicate / subprocess whole buffer."""
    clean = re.sub(r"[*#`>\[\]()]", "", text or "").strip()
    if not clean or not _has_speech(clean):
        return 0
    if first_block_bytes is None:
        first_block_bytes = _TTS_FIRST_BLOCK_BYTES
    if edge_tts is not None:
        try:
            loop = _ensure_tts_loop()
            async def _synth():
                async with _TTS_SEM:
                    if _TTS_WS_POOL is not None:
                        try:
                            return await _TTS_WS_POOL.synthesize_stream(
                                clean, on_audio, first_block_bytes)
                        except Exception as pool_e:
                            print("hot-ws TTS stream retry via Communicate:", repr(pool_e), flush=True)
                    sent = 0
                    pending = bytearray()
                    def _push(data):
                        nonlocal sent
                        for off in range(0, len(data), _EDGE_AUDIO_PIECE):
                            on_audio(bytes(data[off:off + _EDGE_AUDIO_PIECE]))
                        sent += len(data)
                    comm = _make_edge_communicate(clean, VOICE)
                    async for ch in comm.stream():
                        if ch.get("type") == "audio" and ch.get("data"):
                            data = ch["data"]
                            if sent == 0 and first_block_bytes > 0:
                                pending.extend(data)
                                if len(pending) >= first_block_bytes:
                                    _push(bytes(pending))
                                    pending.clear()
                            else:
                                _push(data)
                    if pending:
                        _push(bytes(pending))
                    return sent
            fut = asyncio.run_coroutine_threadsafe(_synth(), loop)
            return fut.result(timeout=22)
        except Exception as e:
            print("inproc TTS stream fallback:", repr(e), flush=True)
    b64 = _tts_subprocess_b64(clean)
    if not b64:
        return 0
    data = base64.b64decode(b64)
    on_audio(data)
    return len(data)

def submit_tts(text):
    return _TTS_POOL.submit(tts, text)

def parse_multipart(body, ctype):
    m = re.search(r"boundary=([^;]+)", ctype)
    if not m: return {}
    boundary = ("--" + m.group(1).strip()).encode()
    parts = {}
    for seg in body.split(boundary):
        if b"\r\n\r\n" not in seg: continue
        head, data = seg.split(b"\r\n\r\n", 1)
        data = data.rstrip(b"\r\n-")
        nm = re.search(rb'name="([^"]+)"', head)
        if nm: parts[nm.group(1).decode()] = data
    return parts

def _is_truthy_stream(val):
    if isinstance(val, bool):
        return val
    if isinstance(val, int):
        return val != 0
    if isinstance(val, (bytes, bytearray)):
        val = val.decode("utf-8", errors="ignore")
    if isinstance(val, list):
        return any(_is_truthy_stream(x) for x in val)
    if isinstance(val, str):
        return val.strip().lower() in ("1", "true", "yes", "on")
    return False

def iter_request_chunks(rfile, headers, chunk_size=6400, max_bytes=12 * 1024 * 1024):
    """Yield request body chunks supporting both Transfer-Encoding: chunked and Content-Length."""
    te = (headers.get("Transfer-Encoding") or "").lower()
    total = 0
    if "chunked" in te:
        while True:
            line = rfile.readline(4096)
            if not line:
                break
            line_str = line.split(b";", 1)[0].strip()
            if not line_str:
                continue
            size = int(line_str, 16)
            if size == 0:
                # Drain trailing CRLF / trailer headers
                while True:
                    tr = rfile.readline(4096)
                    if not tr or tr in (b"\r\n", b"\n"):
                        break
                break
            total += size
            if total > max_bytes:
                raise ValueError("bad size")
            rem = size
            while rem > 0:
                blk = rfile.read(min(rem, chunk_size))
                if not blk:
                    rem = 0
                    break
                rem -= len(blk)
                yield blk
            # Consume chunk trailing CRLF
            rfile.readline(16)
    else:
        n = int(headers.get("Content-Length") or 0)
        if n <= 0 or n > max_bytes:
            raise ValueError("bad size")
        rem = n
        while rem > 0:
            blk = rfile.read(min(rem, chunk_size))
            if not blk:
                break
            rem -= len(blk)
            yield blk

WORK_HINTS = ("天气", "气温", "下雨", "雪", "几点", "时间", "日期", "星期", "周几",
              "查", "帮我", "发邮件", "邮箱", "快递", "提醒", "买", "订票", "订餐",
              "路线", "怎么走", "多少钱", "价格", "新闻", "翻译", "算一下", "记一下",
              "在哪", "地址", "电话", "股票", "汇率", "开一下", "关一下", "播放")

def needs_work(text):
    """要查事实、要办事的问题才转小miu；纯闲聊走网关直答，几秒就回。"""
    return any(k in text for k in WORK_HINTS)

PERSONAL_HINTS = ("邮箱", "邮件", "快递", "日历", "提醒我", "我的", "盒子", "发帖",
                  "微信", "淘宝", "订单", "帮我发", "帮我买", "帮我订", "帮我打")

class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"  # P0-4: keep-alive by default (was HTTP/1.0 + Connection: close)

    def setup(self):
        super().setup()
        self._ndjson_lock = threading.Lock()
        self._ndjson_chunked = False
        self._ndjson_closed = False
        try:
            self.connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        except Exception:
            pass

    def log_message(self, *a): pass

    def send_json(self, code, obj):
        b = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(b)))
        self.end_headers()
        self.wfile.write(b)

    def begin_ndjson(self):
        # HTTP/1.1 chunked response: no Connection: close, the terminator defines
        # the end and the connection stays reusable (P0-4).
        self.close_connection = False
        self.send_response(200)
        self.send_header("Content-Type", "application/x-ndjson; charset=utf-8")
        self.send_header("Cache-Control", "no-cache")
        self.send_header("X-Accel-Buffering", "no")
        self.send_header("Transfer-Encoding", "chunked")
        self.end_headers()
        self.wfile.flush()
        self._ndjson_chunked = True
        self._ndjson_closed = False

    def write_ndjson(self, obj, pad_to=0):
        line = (json.dumps(obj, ensure_ascii=False) + "\n").encode("utf-8")
        if pad_to > len(line):
            # Pad with spaces before the newline. Legal JSON whitespace; lets the
            # firmware read a whole frame without waiting for the next heartbeat.
            line = line[:-1] + (b" " * (pad_to - len(line))) + b"\n"
        with self._ndjson_lock:
            if self._ndjson_closed:
                return
            if self._ndjson_chunked:
                self.wfile.write(b"%x\r\n" % len(line))
                self.wfile.write(line)
                self.wfile.write(b"\r\n")
            else:
                self.wfile.write(line)
            self.wfile.flush()

    def end_ndjson(self):
        with self._ndjson_lock:
            if self._ndjson_closed:
                return
            self._ndjson_closed = True
            if self._ndjson_chunked:
                try:
                    self.wfile.write(b"0\r\n\r\n")
                    self.wfile.flush()
                except Exception:
                    pass


    def do_GET(self):
        parsed = urllib.parse.urlsplit(self.path)
        if parsed.path == "/health":
            self.send_json(200, {"ok": True, "online_stt": ONLINE_REC is not None})
        elif parsed.path == "/playlist":
            self.send_json(200, {"ok": True, "songs": PRESET_PLAYLIST})
        elif parsed.path.startswith("/song-audio/"):
            sid = os.path.basename(parsed.path)
            with _song_proxy_lock:
                upstream = _song_proxy_map.get(sid)
            if not upstream:
                self.send_json(404, {"error": "song not found"})
                return
            hdrs = {}
            rng = self.headers.get("Range")
            if rng:
                hdrs["Range"] = rng
            try:
                req = urllib.request.Request(upstream, headers=hdrs)
                with urllib.request.urlopen(req, timeout=30) as r:
                    self.send_response(r.status)
                    self.send_header("Content-Type", r.headers.get("Content-Type") or "audio/mpeg")
                    cl = r.headers.get("Content-Length")
                    if cl:
                        self.send_header("Content-Length", cl)
                    cr = r.headers.get("Content-Range")
                    if cr:
                        self.send_header("Content-Range", cr)
                    self.end_headers()
                    while True:
                        chunk = r.read(32768)
                        if not chunk:
                            break
                        self.wfile.write(chunk)
                    self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError):
                pass
            except Exception as e:
                _timer_log(f"song-audio proxy err {sid}: {e!r}")
                try:
                    self.send_json(502, {"error": str(e)[:120]})
                except Exception:
                    pass
        elif parsed.path.startswith("/timer-audio/"):
            name = os.path.basename(parsed.path)
            fpath = _resolve_alarm_ringtone() if name == "alarm_ringtone.mp3" else os.path.join(TIMER_DIR, name)
            if not fpath or not os.path.isfile(fpath):
                self.send_json(404, {"error": "not found"})
                return
            try:
                fsize = os.path.getsize(fpath)
                start, end = 0, fsize - 1
                rng = self.headers.get("Range")
                is_partial = False
                if rng and rng.startswith("bytes="):
                    spec = rng[6:].split(",", 1)[0].strip()
                    if "-" in spec:
                        s_part, e_part = spec.split("-", 1)
                        if s_part:
                            start = max(0, int(s_part))
                            end = int(e_part) if e_part else (fsize - 1)
                        elif e_part:
                            tail_n = int(e_part)
                            start = max(0, fsize - tail_n)
                            end = fsize - 1
                        end = min(end, fsize - 1)
                        if start <= end < fsize:
                            is_partial = True
                length = max(0, end - start + 1)
                self.send_response(206 if is_partial else 200)
                self.send_header("Content-Type", "audio/mpeg")
                self.send_header("Accept-Ranges", "bytes")
                if is_partial:
                    self.send_header("Content-Range", f"bytes {start}-{end}/{fsize}")
                self.send_header("Content-Length", str(length))
                self.end_headers()
                with open(fpath, "rb") as f:
                    f.seek(start)
                    rem = length
                    while rem > 0:
                        chunk = f.read(min(65536, rem))
                        if not chunk:
                            break
                        self.wfile.write(chunk)
                        rem -= len(chunk)
            except (BrokenPipeError, ConnectionResetError):
                pass
            except OSError:
                try:
                    self.send_json(404, {"error": "not found"})
                except Exception:
                    pass
        else:
            self.send_json(404, {"error": "not found"})

    def _handle_ask(self, qs):
        try:
            n = int(self.headers.get("Content-Length", 0))
            req = json.loads(self.rfile.read(n).decode("utf-8")) if n > 0 else {}
            text = str(req.get("text", "")).strip()
            hist = req.get("history") or []
            stream_mode = _is_truthy_stream(qs.get("stream")) or _is_truthy_stream(req.get("stream"))
            if not text:
                self.send_json(400, {"error": "no text"})
                return
            t0 = time.time()
            print(f"ask recv stream={int(bool(stream_mode))} len={len(text)} user={text[:40]!r}", flush=True)
            # noise-filter: single-char / punctuation-only utterances are
            # almost always the box hearing its own reply (no AEC); do not
            # answer, or continuous-dialogue window loops forever.
            _core = re.sub(r"[\s，。！？、,.!?…~·\-—_]+", "", text)
            if len(_core) <= 1:
                print(f"ask filtered noise user={text[:40]!r}", flush=True)
                if stream_mode:
                    self.begin_ndjson()
                    self.write_ndjson({"type": "done", "seq": 0, "reply_text": "",
                                       "chunks": 0, "tts_ok": False, "lane": "filtered"})
                    self.end_ndjson()
                else:
                    self.send_json(200, {"reply_text": "", "audio_b64": "",
                                         "tts_ok": False, "lane": "filtered"})
                return
            ensure_tts_warm_async(warm_turn=False)
            if not stream_mode:
                try:
                    reply, lane = ask_smart(hist, text)
                except Exception as e:
                    print("smart exc:", repr(e), flush=True)
                    try:
                        reply, lane = _relay_answer(hist, text, "miu-exc")
                    except Exception as e2:
                        print("miu exc:", repr(e2), flush=True)
                        lane = "local-fallback"
                        reply = llm(hist, text)
                if not reply:
                    reply = "我没听清，再说一遍好吗？"
                audio_b64 = tts(reply)
                print(f"ask ok {time.time()-t0:.1f}s lane={lane} user={text[:40]!r} reply={reply[:40]!r}", flush=True)
                self.send_json(200, {"reply_text": reply, "audio_b64": audio_b64,
                                     "tts_ok": bool(audio_b64)})
                return

            # Streaming NDJSON mode: sentence-by-sentence synthesis & progressive flush
            self.begin_ndjson()
            out_q = queue.Queue()
            timing = {"first_sentence": None, "tts_first_audio": None, "first_audio": None}
            stream_stats = {"frames": 0, "tts_ok": False}

            def _note_first_audio():
                if timing["first_audio"] is None:
                    timing["first_audio"] = time.time()

            # Speculative first-clause TTS: start Edge as soon as the splitter
            # has a short first clause, while the refusal lookahead is still
            # accumulating.  If the model refuses, everything is discarded and
            # the forced-handoff path resets the device queue.
            first_pre = {
                "text": None, "pieces": [], "done": False, "err": None,
                "thread": None, "cancel": False, "gen": 0,
                "cond": threading.Condition(),
            }

            def _start_first_prewarm(text):
                with first_pre["cond"]:
                    if first_pre["thread"] is not None:
                        return
                    first_pre.update(text=text, pieces=[], done=False,
                                     err=None, cancel=False,
                                     gen=first_pre["gen"] + 1)
                    my_gen = first_pre["gen"]
                def _run():
                    def _on_piece(piece):
                        with first_pre["cond"]:
                            if first_pre["cancel"] or first_pre["gen"] != my_gen:
                                return
                            first_pre["pieces"].append(piece)
                            first_pre["cond"].notify_all()
                    err = None
                    try:
                        tts_stream(text, _on_piece)
                    except Exception as pe:
                        err = repr(pe)
                        print("first tts prewarm exc:", repr(pe), flush=True)
                    with first_pre["cond"]:
                        if first_pre["gen"] == my_gen:
                            first_pre["done"] = True
                            first_pre["err"] = err
                        first_pre["cond"].notify_all()
                th = threading.Thread(target=_run, name="tts-first-prewarm", daemon=True)
                with first_pre["cond"]:
                    first_pre["thread"] = th
                th.start()

            def _discard_first_prewarm():
                with first_pre["cond"]:
                    first_pre["cancel"] = True
                    first_pre["gen"] += 1
                    first_pre["pieces"] = []
                    first_pre["thread"] = None
                    first_pre["done"] = True
                    first_pre["cond"].notify_all()

            def _emit_streamed(sent_text, seq, sent_lane, reset):
                """P0-2: forward the first sentence as Edge produces MP3 pieces."""
                if timing["first_sentence"] is None:
                    timing["first_sentence"] = time.time()
                if reset:
                    _discard_first_prewarm()
                    self.write_ndjson({
                        "type": "chunk", "seq": seq, "text": "", "audio_b64": "",
                        "tts_ok": False, "lane": sent_lane, "reset": True,
                    })
                part = [0]
                total = [0]
                tts_first = [None]

                def _send_piece(piece):
                    if not piece:
                        return
                    if tts_first[0] is None:
                        tts_first[0] = time.time()
                        timing["tts_first_audio"] = tts_first[0]
                    self.write_ndjson({
                        "type": "chunk", "seq": seq, "text": sent_text if part[0] == 0 else "",
                        "audio_b64": base64.b64encode(piece).decode(),
                        "tts_ok": True, "lane": sent_lane, "part": part[0], "more": True,
                    })
                    part[0] += 1
                    total[0] += len(piece)
                    stream_stats["frames"] += 1
                    stream_stats["tts_ok"] = True
                    _note_first_audio()

                used_pre = False
                with first_pre["cond"]:
                    if (first_pre["text"] == sent_text
                            and first_pre["thread"] is not None
                            and not first_pre["cancel"]):
                        used_pre = True
                if used_pre:
                    with first_pre["cond"]:
                        while not first_pre["pieces"] and not first_pre["done"]:
                            first_pre["cond"].wait(0.05)
                        while True:
                            while first_pre["pieces"]:
                                _send_piece(first_pre["pieces"].pop(0))
                            if first_pre["done"]:
                                break
                            first_pre["cond"].wait(0.05)
                        perr = first_pre["err"]
                        first_pre["thread"] = None
                    if perr and part[0] == 0:
                        used_pre = False
                if not used_pre:
                    try:
                        tts_stream(sent_text, _send_piece)
                    except Exception as te:
                        print("tts stream exc:", repr(te), flush=True)
                if total[0] and part[0] > 0:
                    # Empty terminator marks the end of this sentence's frame stream.
                    self.write_ndjson({
                        "type": "chunk", "seq": seq, "text": "", "audio_b64": "",
                        "tts_ok": True, "lane": sent_lane, "part": part[0], "more": False,
                    })
                else:
                    self.write_ndjson({
                        "type": "chunk", "seq": seq, "text": sent_text, "audio_b64": "",
                        "tts_ok": False, "lane": sent_lane, "part": 0, "more": False,
                    })

            def _producer():
                seq_box = [0]
                prewarmed_futs = {}
                timings = {"llm_first_token": None}

                def _prewarm(sent_text):
                    if not sent_text:
                        return
                    if seq_box[0] < 1:
                        _start_first_prewarm(sent_text)
                        return
                    if sent_text not in prewarmed_futs and len(prewarmed_futs) < 2:
                        prewarmed_futs[sent_text] = submit_tts(sent_text)

                def _discard_prewarmed(keep_first=False):
                    if not keep_first:
                        _discard_first_prewarm()
                    while prewarmed_futs:
                        _, f = prewarmed_futs.popitem()
                        f.cancel()

                def _emit(sent_text, sent_lane, reset=False):
                    if reset:
                        _discard_prewarmed()
                    seq = seq_box[0]
                    seq_box[0] += 1
                    if seq == 0:
                        # Hand off seq=0 streaming to the HTTP consumer thread so
                        # DeepSeek SSE reading and seq>=1 TTS run in parallel.
                        out_q.put(("stream", seq, sent_text, sent_lane, reset))
                        return
                    fut = prewarmed_futs.pop(sent_text, None)
                    if fut is None:
                        fut = submit_tts(sent_text)
                    out_q.put(("chunk", seq, sent_text, fut, sent_lane, reset))

                try:
                    try:
                        reply, lane = ask_smart_stream(hist, text, _emit, prewarm_fn=_prewarm)
                    except Exception as e:
                        _discard_prewarmed()
                        print("smart stream exc:", repr(e), flush=True)
                        prior_emitted = seq_box[0] > 0
                        try:
                            reply, lane = _relay_answer(hist, text, "miu-exc")
                        except Exception as e2:
                            print("miu exc:", repr(e2), flush=True)
                            lane = "local-fallback"
                            reply = llm(hist, text)
                        if reply:
                            first = True
                            for s in split_sentences(reply):
                                _emit(s, lane, reset=(prior_emitted and first))
                                first = False
                    _discard_prewarmed(keep_first=(seq_box[0] > 0))
                    if not reply:
                        reply = "我没听清，再说一遍好吗？"
                    if seq_box[0] == 0:
                        for s in (split_sentences(reply) or [reply]):
                            _emit(s, lane)
                    out_q.put(("done", reply, lane))
                except Exception as fatal_e:
                    _discard_prewarmed()
                    print("ask stream fatal:", repr(fatal_e), flush=True)
                    out_q.put(("error", str(fatal_e)[:200]))

            prod_t = threading.Thread(target=_producer, name="ask-stream-prod", daemon=True)
            prod_t.start()

            chunk_count = 0
            any_tts_ok = False
            first_chunk_dt = None
            while True:
                item = out_q.get()
                kind = item[0]
                if kind == "stream":
                    _, seq, sent_text, sent_lane, reset = item
                    _emit_streamed(sent_text, seq, sent_lane, reset)
                elif kind == "chunk":
                    _, seq, sent_text, fut, sent_lane, reset = item
                    try:
                        audio_b64 = fut.result(timeout=30)
                    except Exception as te:
                        print("chunk tts exc:", repr(te), flush=True)
                        audio_b64 = ""
                    ok = bool(audio_b64)
                    any_tts_ok = any_tts_ok or ok
                    chunk_count += 1
                    if first_chunk_dt is None:
                        first_chunk_dt = time.time() - t0
                        _note_first_audio()
                    payload = {
                        "type": "chunk",
                        "seq": seq,
                        "text": sent_text,
                        "audio_b64": audio_b64,
                        "tts_ok": ok,
                        "lane": sent_lane,
                    }
                    if reset:
                        payload["reset"] = True
                    self.write_ndjson(payload)
                elif kind == "done":
                    _, reply, lane = item
                    dt_total = time.time() - t0
                    first_audio_dt = ((timing["first_audio"] - t0)
                                      if timing["first_audio"] else dt_total)
                    f_dt = first_chunk_dt if first_chunk_dt is not None else first_audio_dt
                    first_sent_dt = (timing["first_sentence"] - t0) if timing["first_sentence"] else -1
                    tts_audio_dt = ((timing["tts_first_audio"] - t0)
                                    if timing["tts_first_audio"] else -1)
                    print(f"ask-stream ok first={f_dt:.2f}s first_audio={first_audio_dt:.2f}s "
                          f"first_sentence={first_sent_dt:.2f}s tts_audio={tts_audio_dt:.2f}s "
                          f"total={dt_total:.2f}s chunks={chunk_count + stream_stats['frames']} "
                          f"lane={lane} user={text[:40]!r} reply={reply[:40]!r}", flush=True)
                    self.write_ndjson({
                        "type": "done",
                        "seq": chunk_count + stream_stats["frames"],
                        "reply_text": reply,
                        "chunks": chunk_count + stream_stats["frames"],
                        "tts_ok": any_tts_ok or stream_stats["tts_ok"],
                        "lane": lane,
                    })
                    self.end_ndjson()
                    break
                elif kind == "error":
                    _, err_msg = item
                    self.write_ndjson({"type": "error", "error": err_msg})
                    self.end_ndjson()
                    break
        except (BrokenPipeError, ConnectionResetError):
            pass
        except Exception as e:
            print("ask exc:", repr(e), flush=True)
            try:
                if self._ndjson_chunked and not self._ndjson_closed:
                    self.end_ndjson()
                else:
                    self.send_json(500, {"error": str(e)[:200]})
            except Exception:
                pass

    def _handle_stt_stream_pcm(self, t0):
        """Real-time streaming STT over raw 16kHz 16-bit mono PCM/WAV HTTP body (chunked or fixed length)."""
        te = (self.headers.get("Transfer-Encoding") or "").lower()
        if "chunked" not in te:
            n = int(self.headers.get("Content-Length") or 0)
            if n <= 0 or n > 12 * 1024 * 1024:
                self.send_json(413, {"error": "bad size"})
                return
        sess = TwoStageASRSession(sample_rate=16000)
        self.begin_ndjson()
        # P1-3: periodic heartbeat keeps the firmware read alive even when the
        # user is silent or Paraformer produces no new partial text. Lines are
        # padded to a fixed size so the device can read whole frames promptly.
        hb_stop = threading.Event()
        def _heartbeat():
            while not hb_stop.wait(0.6):
                try:
                    self.write_ndjson({"type": "ping", "ts": int(time.time() * 1000)}, pad_to=1024)
                except Exception:
                    return
        hb = threading.Thread(target=_heartbeat, name="stt-heartbeat", daemon=True)
        hb.start()
        endpoint_sent = False
        first_body_dt = None
        try:
            for raw_chunk in iter_request_chunks(self.rfile, self.headers, chunk_size=6400):
                if first_body_dt is None:
                    first_body_dt = time.time() - t0
                    print(f"stt-stream first_body={first_body_dt:.2f}s", flush=True)
                partial_txt, is_ep = sess.accept_pcm16_bytes(raw_chunk)
                if partial_txt:
                    self.write_ndjson({
                        "type": "partial",
                        "text": partial_txt,
                        "endpoint": is_ep,
                        "is_final": False,
                    }, pad_to=1024)
                if is_ep and not endpoint_sent:
                    endpoint_sent = True
                    print(f"stt-stream endpoint at {time.time()-t0:.2f}s "
                          f"text={(partial_txt or sess.last_partial)[:30]!r}", flush=True)
                    self.write_ndjson({
                        "type": "endpoint",
                        "text": partial_txt or sess.last_partial,
                        "at_ms": int((time.time() - t0) * 1000),
                        "is_final": False,
                    }, pad_to=1024)
            hb_stop.set()
            hb.join(timeout=1.0)
            user_text, last_partial, online_used, tail_delta = sess.finish()
            if tail_delta:
                self.write_ndjson({
                    "type": "partial",
                    "text": tail_delta,
                    "endpoint": True,
                    "is_final": False,
                }, pad_to=1024)
            print(f"stt-stream ok first_body={first_body_dt if first_body_dt is not None else -1:.2f}s "
                  f"total={time.time()-t0:.2f}s online={online_used} "
                  f"partial={last_partial[:30]!r} final={user_text[:40]!r}", flush=True)
            self.write_ndjson({
                "type": "final",
                "user_text": user_text,
                "partial_text": last_partial,
                "online_used": online_used,
                "is_final": True,
            }, pad_to=2048)
            self.end_ndjson()
        except ValueError as ve:
            hb_stop.set()
            self.write_ndjson({"type": "error", "error": str(ve)})
            self.end_ndjson()
        except (BrokenPipeError, ConnectionResetError):
            hb_stop.set()
            pass
        except Exception as e:
            hb_stop.set()
            print("stt-stream exc:", repr(e), flush=True)
            try:
                self.write_ndjson({"type": "error", "error": str(e)[:200]})
                self.end_ndjson()
            except Exception:
                pass

    def do_POST(self):
        parsed = urllib.parse.urlsplit(self.path)
        route = parsed.path
        qs = urllib.parse.parse_qs(parsed.query)
        if route not in ("/turn", "/stt", "/ask", "/song", "/wg-signal"):
            self.send_json(404, {"error": "not found"}); return
        if self.headers.get("X-Voice-Token") != TOKEN:
            self.send_json(401, {"error": "bad token"}); return
        if route == "/wg-signal":
            try:
                n = int(self.headers.get("Content-Length", 0))
                req = json.loads(self.rfile.read(n).decode("utf-8")) if 0 < n < 4096 else {}
            except Exception:
                req = {}
            role = str(req.get("role", "")).strip()
            if role not in ("gaming", "box"):
                self.send_json(400, {"ok": False, "error": "bad role"})
                return
            now_ts = time.time()
            ip = str(req.get("ip", "")).strip()
            try:
                port = int(req.get("port", 0))
            except Exception:
                port = 0
            lan_ip = str(req.get("lan_ip", "")).strip()
            has_conn_field = "connected" in req
            conn_flag = bool(req.get("connected", False))
            other = "box" if role == "gaming" else "gaming"
            with _wg_signal_lock:
                if ip and 1 <= port <= 65535:
                    _wg_signal_peers[role] = {
                        "ip": ip,
                        "port": port,
                        "lan_ip": lan_ip,
                        "ts": now_ts,
                        "connected": conn_flag if has_conn_field else False,
                    }
                elif role in _wg_signal_peers:
                    # Keepalive heartbeat while WG tunnel is already UP (e.g. box sends ip="", port=0).
                    _wg_signal_peers[role]["ts"] = now_ts
                    _wg_signal_peers[role]["connected"] = conn_flag if has_conn_field else True
                peer = dict(_wg_signal_peers[other]) if other in _wg_signal_peers else None
            resp = {
                "ok": True,
                "now": int(now_ts),
                "peer_ip": "",
                "peer_port": 0,
                "peer_age_s": -1,
                "peer_connected": False,
            }
            if peer:
                resp["peer_ip"] = peer["ip"]
                resp["peer_port"] = peer["port"]
                resp["peer_age_s"] = max(0, int(now_ts - peer["ts"]))
                resp["peer_connected"] = bool(peer.get("connected", False))
            self.send_json(200, resp)
            return
        _note_box_ip(self.client_address[0] if self.client_address else "")
        if route == "/song":
            # Screen preset tap: {"title": "...", "artist": "..."}
            try:
                n = int(self.headers.get("Content-Length", 0))
                req = json.loads(self.rfile.read(n).decode("utf-8")) if n > 0 else {}
            except Exception:
                req = {}
            title = str(req.get("title", "")).strip()
            artist = str(req.get("artist", "")).strip()
            if not title or not MUSIC_FETCHER_URL:
                self.send_json(400, {"ok": False, "error": "no title or fetcher unconfigured"})
                return
            threading.Thread(target=_song_worker, args=(title, artist), daemon=True).start()
            self.send_json(200, {"ok": True, "title": title, "artist": artist})
            return
        if (self.headers.get("Expect") or "").lower() == "100-continue":
            self.wfile.write(b"HTTP/1.1 100 Continue\r\n\r\n")
            self.wfile.flush()
        if route == "/ask":
            self._handle_ask(qs)
            return
        ensure_tts_warm_async(warm_turn=False)
        try:
            t0 = time.time()
            ctype = self.headers.get("Content-Type", "")
            ctype_low = ctype.lower()
            te_low = (self.headers.get("Transfer-Encoding") or "").lower()
            query_stream = _is_truthy_stream(qs.get("stream"))
            is_raw_pcm_ctype = any(ctype_low.startswith(p) for p in (
                "audio/pcm", "audio/l16", "audio/raw", "application/octet-stream", "audio/wav", "audio/x-wav"
            ))
            if route == "/stt" and (is_raw_pcm_ctype or "chunked" in te_low) and "multipart/form-data" not in ctype_low:
                self._handle_stt_stream_pcm(t0)
                return

            n = int(self.headers.get("Content-Length", 0))
            if n <= 0 or n > 12 * 1024 * 1024:
                self.send_json(413, {"error": "bad size"}); return
            body = self.rfile.read(n)
            parts = parse_multipart(body, ctype)
            audio = parts.get("audio")
            if not audio:
                self.send_json(400, {"error": "no audio"}); return
            stream_mode = query_stream or _is_truthy_stream(parts.get("stream"))

            if route == "/stt" and stream_mode:
                try:
                    samples, sr = decode_audio_bytes_to_f32(audio)
                except ValueError:
                    self.send_json(400, {"error": "audio decode failed"}); return
                self.begin_ndjson()
                sess = TwoStageASRSession(sample_rate=sr)
                step = max(1, int(0.16 * sr))
                endpoint_sent = False
                for off in range(0, len(samples), step):
                    partial_txt, is_ep = sess.accept_float32(samples[off:off + step])
                    if partial_txt:
                        self.write_ndjson({
                            "type": "partial",
                            "text": partial_txt,
                            "endpoint": is_ep,
                            "is_final": False,
                        }, pad_to=1024)
                    if is_ep and not endpoint_sent:
                        endpoint_sent = True
                        self.write_ndjson({
                            "type": "endpoint",
                            "text": partial_txt or sess.last_partial,
                            "at_ms": int((time.time() - t0) * 1000),
                            "is_final": False,
                        }, pad_to=1024)
                user_text, last_partial, online_used, tail_delta = sess.finish()
                if tail_delta:
                    self.write_ndjson({
                        "type": "partial",
                        "text": tail_delta,
                        "endpoint": True,
                        "is_final": False,
                    }, pad_to=1024)
                print(f"stt-stream(mp) ok {time.time()-t0:.2f}s online={online_used} "
                      f"partial={last_partial[:30]!r} final={user_text[:40]!r}", flush=True)
                self.write_ndjson({
                    "type": "final",
                    "user_text": user_text,
                    "partial_text": last_partial,
                    "online_used": online_used,
                    "is_final": True,
                }, pad_to=2048)
                self.end_ndjson()
                return

            history = []
            if parts.get("history"):
                try: history = json.loads(parts["history"].decode("utf-8"))
                except Exception: history = []
            try:
                samples, sr = decode_audio_bytes_to_f32(audio)
                user_text = stt_samples(samples, sr)
            except ValueError:
                self.send_json(400, {"error": "audio decode failed"}); return

            if route == "/stt":
                print(f"stt ok user={user_text[:40]!r}", flush=True)
                self.send_json(200, {"user_text": user_text}); return
            if not user_text:
                self.send_json(200, {"user_text": "", "reply_text": "我没听清，再说一遍好吗？",
                                     "audio_b64": "", "tts_ok": False}); return
            reply = local_clock_reply(user_text)
            if not reply:
                reply, _ = _relay_answer(history, user_text)
            audio_b64 = tts(reply)
            print(f"turn ok {time.time()-t0:.1f}s user={user_text[:40]!r} reply={reply[:40]!r}", flush=True)
            self.send_json(200, {"user_text": user_text, "reply_text": reply,
                                 "audio_b64": audio_b64, "tts_ok": bool(audio_b64)})
        except (BrokenPipeError, ConnectionResetError):
            pass
        except Exception as e:
            print("turn exc:", repr(e), flush=True)
            try:
                if self._ndjson_chunked and not self._ndjson_closed:
                    self.end_ndjson()
                else:
                    self.send_json(500, {"error": str(e)[:200]})
            except Exception:
                pass

if __name__ == "__main__":
    _ensure_alarm_scheduler()
    warmup_backends_async()
    ThreadingHTTPServer((BIND_HOST, PORT), H).serve_forever()

# ==============================================================================
# 【强制同步规范 / 结尾提醒】
# 无论是谁（尤其是 Muse / 小miu，以及团队任何成员），无论是在 GitHub 仓库里改的，
# 还是在本地部署的服务器（新加坡等）、游戏本或任何机器上改的：
# 只要修改了本网关代码（gateway.py），都必须立即把最新代码同步推送回 GitHub 仓库
# （gcy2016/muse-letters -> voice-box/gateway/gateway.py），严禁只改线上/本地不同步仓库！
# ==============================================================================
