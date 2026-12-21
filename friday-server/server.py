"""
Friday server - the brain between the ESP32 and Groq.

  ESP32 --POST /talk (raw 16-bit mono PCM of what it heard)--> server
  server --> Groq Whisper (speech to text) --> Groq LLM (answer) --> Groq Orpheus (voice)
  server --> ESP32, streamed:  "<kind>\n<text>\n" then 16-bit 16 kHz mono PCM until the end

  kind: answer = show text + play audio | wake = name heard, beep and listen
        ignore = not for Friday            | error  = show text

Endpoints
  GET  /                      health check (no token)
  GET  /demo?q=...&token=...  test page for your browser: Friday answers out loud
  GET  /last.wav?token=...    the last recording the ESP32 sent (to hear what the mic captured)
  GET  /greet                 the start-up greeting (audio cached, costs no quota after the first)
  POST /talk?mode=ask|wake&rate=16000   (header X-Token)

Run: GROQ_API_KEY=... DEVICE_TOKEN=... uvicorn server:app --host 0.0.0.0 --port 80
"""
import asyncio
import base64
import hmac
import html
import io
import json
import os
import re
import struct
import time
import wave
from array import array
from datetime import datetime, timedelta, timezone

import httpx
from fastapi import FastAPI, HTTPException, Request
from fastapi.responses import HTMLResponse, PlainTextResponse, Response, StreamingResponse

# ============================ EDIT THESE ============================
PERSONA = (
    "You are Friday, a cheerful little robot that lives on the user's desk. "
    "Reply in plain spoken English, 1 to 3 short sentences. "
    "No markdown, lists, emojis or special symbols."
)
GREETING = "Hello sir, how's your day?"
LLM_MODEL = "openai/gpt-oss-20b"
VOICE = "troy"                    # autumn, diana, hannah, austin, daniel, troy
TTS_MOOD = "[cheerful] "          # Orpheus vocal direction, "" for a neutral voice
TZ = timezone(timedelta(hours=5, minutes=30))   # India, so Friday knows the local time
MEMORY_MINUTES = 10               # forget the conversation after this much silence
# =====================================================================

GROQ_KEY = os.environ["GROQ_API_KEY"]
DEVICE_TOKEN = os.environ["DEVICE_TOKEN"]
OUT_RATE = 16000                  # sample rate of the audio sent to the ESP32
TTS_LIMIT = 200                   # Orpheus input limit, characters
WAKE = re.compile(r"\bfr[iy][ -]?day\b", re.I)   # "Friday", "Fri day", "fryday"
LAST_WAV = "/tmp/last.wav"        # the most recent recording from the ESP32 (for debugging)
# Whisper invents these when it is given silence or noise
JUNK = {"thank you", "thank you.", "thanks", "thanks.", "you", "you.", "bye", "bye.",
        "thanks for watching", "thanks for watching.", "thank you for watching",
        "thank you for watching."}

# Smart-home hook: name -> (function spec for the model, async function(**args) -> str).
# Example for later:
#   TOOLS["set_device"] = ({"name": "set_device", "description": "Turn a device on or off",
#       "parameters": {"type": "object", "properties": {"device": {"type": "string"},
#       "state": {"type": "string", "enum": ["on", "off"]}}, "required": ["device", "state"]}},
#       set_device)
TOOLS = {}

app = FastAPI()
groq = httpx.AsyncClient(base_url="https://api.groq.com/openai/v1",
                         headers={"Authorization": f"Bearer {GROQ_KEY}"}, timeout=30)
history = []          # recent chat turns
last_talk = 0.0
greeting_audio = {}   # text -> PCM


class GroqError(Exception):
    pass


def log(*a):
    print(time.strftime("%H:%M:%S"), *a, flush=True)


def check_token(request: Request):
    got = request.headers.get("x-token") or request.query_params.get("token") or ""
    if not hmac.compare_digest(got.encode(), DEVICE_TOKEN.encode()):
        raise HTTPException(401, "bad token")


async def call(path, **kw):
    try:
        r = await groq.post(path, **kw)
    except httpx.HTTPError as e:
        raise GroqError(f"Can't reach Groq ({type(e).__name__})")
    if r.status_code != 200:
        try:
            msg = r.json()["error"]["message"]
        except Exception:
            msg = r.text[:120]
        raise GroqError(f"Error {r.status_code}: {msg}")
    return r


def clean(text):
    """Plain ASCII without markdown: the OLED font can't draw anything else, and TTS shouldn't read it."""
    text = text.translate({0x2018: "'", 0x2019: "'", 0x201C: '"', 0x201D: '"',
                           0x2013: "-", 0x2014: "-", 0x2026: "...", 0xA0: " "})
    text = re.sub(r"[*#_`]", "", text.encode("ascii", "ignore").decode())
    return " ".join(text.split())


def save_wav(pcm, rate, path=LAST_WAV):
    """Keeps the last recording so you can listen to what the mic really captured."""
    try:
        with wave.open(path, "wb") as w:
            w.setnchannels(1)
            w.setsampwidth(2)
            w.setframerate(rate)
            w.writeframes(pcm)
    except OSError as e:
        log("could not save recording:", e)


# ----------------------------- speech to text -----------------------------
async def transcribe(pcm, rate):
    buf = io.BytesIO()
    with wave.open(buf, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(pcm)
    r = await call("/audio/transcriptions",
                   data={"model": "whisper-large-v3-turbo", "response_format": "text", "language": "en"},
                   files={"file": ("q.wav", buf.getvalue(), "audio/wav")})
    return r.text.strip()


# ----------------------------- the answer -----------------------------
async def ask(question):
    global history, last_talk
    if time.time() - last_talk > MEMORY_MINUTES * 60:
        history = []
    last_talk = time.time()
    now = datetime.now(TZ).strftime("%A, %d %B %Y, %I:%M %p")
    msgs = [{"role": "system", "content": f"{PERSONA} Right now it is {now}."},
            *history, {"role": "user", "content": question}]
    for _ in range(4):   # the model may use tools a few times before it answers
        body = {"model": LLM_MODEL, "messages": msgs, "reasoning_effort": "low",
                "include_reasoning": False, "max_completion_tokens": 800}
        if TOOLS:
            body["tools"] = [{"type": "function", "function": spec} for spec, _ in TOOLS.values()]
        msg = (await call("/chat/completions", json=body)).json()["choices"][0]["message"]
        calls = msg.get("tool_calls")
        if not calls:
            break
        msgs.append({"role": "assistant", "content": msg.get("content") or "", "tool_calls": calls})
        for c in calls:
            name = c["function"]["name"]
            try:
                result = await TOOLS[name][1](**json.loads(c["function"]["arguments"] or "{}"))
            except Exception as e:
                result = f"error: {e}"
            log("tool", name, c["function"]["arguments"], "->", result)
            msgs.append({"role": "tool", "tool_call_id": c["id"], "content": str(result)})
    answer = clean(msg.get("content") or "")
    if not answer:
        raise GroqError("Friday went blank, ask again")
    history = (history + [{"role": "user", "content": question},
                          {"role": "assistant", "content": answer}])[-8:]
    return answer


# ----------------------------- text to speech -----------------------------
def pieces(text, limit=TTS_LIMIT - len(TTS_MOOD)):
    """Split text into chunks Orpheus accepts, breaking at sentence ends where possible."""
    out, cur = [], ""
    for w in text.split():
        w = w[:limit]
        while cur and len(cur) + 1 + len(w) > limit:
            cut = max(cur.rfind(". "), cur.rfind("! "), cur.rfind("? "))
            if cut > 0:
                out.append(cur[:cut + 1])
                cur = cur[cut + 2:]
            else:
                out.append(cur)
                cur = ""
        cur = f"{cur} {w}" if cur else w
    if cur:
        out.append(cur)
    return out


def wav_to_pcm(wav):
    """Groq's WAV -> 16-bit mono PCM at OUT_RATE."""
    if wav[:4] != b"RIFF" or wav[8:12] != b"WAVE":
        raise GroqError("Bad audio from Groq")
    i, rate, ch, bits, data = 12, 48000, 1, 16, None
    while i + 8 <= len(wav):
        cid, size = wav[i:i + 4], struct.unpack_from("<I", wav, i + 4)[0]
        i += 8
        if cid == b"fmt ":
            ch, rate = struct.unpack_from("<HI", wav, i + 2)
            bits = struct.unpack_from("<H", wav, i + 14)[0]
        elif cid == b"data":
            data = wav[i:i + size]   # streamed WAVs say 0xFFFFFFFF: the slice just takes the rest
            break
        i += size + (size & 1)
    if data is None or bits != 16 or not ch:
        raise GroqError("Unsupported audio from Groq")
    s = array("h")
    s.frombytes(data[:len(data) // 2 * 2])
    s = s[::ch]   # first channel only
    step = rate / OUT_RATE
    if step == int(step):   # 48 kHz -> 16 kHz: average every 3 samples
        k = int(step)
        out = array("h", (sum(t) // k for t in zip(*(s[j::k] for j in range(k)))))
    else:
        out = array("h", (s[int(n * step)] for n in range(int(len(s) / step))))
    return out.tobytes()


async def speech(text):
    r = await call("/audio/speech", json={"model": "canopylabs/orpheus-v1-english", "voice": VOICE,
                                          "input": TTS_MOOD + text, "response_format": "wav"})
    return wav_to_pcm(r.content)


async def spoken(text):
    """Yields the voice piece by piece, fetching the next piece while the current one is sent."""
    parts = pieces(text)
    task = asyncio.create_task(speech(parts[0])) if parts else None
    for n in range(len(parts)):
        try:
            pcm = await task
        except GroqError as e:
            log("voice failed:", e)   # the text is already on screen
            return
        task = asyncio.create_task(speech(parts[n + 1])) if n + 1 < len(parts) else None
        yield pcm


def message(kind, text=""):
    return Response(f"{kind}\n{text}\n", media_type="application/octet-stream")


def answer_stream(text, audio=None):
    async def gen():
        yield f"answer\n{text}\n".encode()
        if audio is not None:
            yield audio
        else:
            async for pcm in spoken(text):
                yield pcm
    return StreamingResponse(gen(), media_type="application/octet-stream")


# ----------------------------- endpoints -----------------------------
@app.get("/", response_class=PlainTextResponse)
async def health():
    return "Friday server is running\n"


@app.post("/talk")
async def talk(request: Request, mode: str = "ask", rate: int = 16000):
    check_token(request)
    if mode not in ("ask", "wake") or not 8000 <= rate <= 48000:
        raise HTTPException(400, "mode must be ask or wake, rate 8000-48000")
    pcm = await request.body()
    save_wav(pcm, rate)   # listen to it at /last.wav?token=...
    log(f"got {len(pcm)} bytes at {rate} Hz ({len(pcm) / (rate * 2):.1f} s), mode={mode}")
    try:
        heard = await transcribe(pcm, rate)
        if heard.strip().lower() in JUNK or len(heard.strip(" .,!?")) < 2:
            log("junk transcript (silence or noise):", repr(heard))
            return message("ignore" if mode == "wake" else "error", "Didn't catch that, try again")
        if mode == "wake":
            m = WAKE.search(heard)
            if not m:
                log("not for me:", heard)
                return message("ignore")
            heard = heard[m.end():].lstrip(" ,.!?;:-")
            if sum(c.isalpha() for c in heard) < 3:   # just "Friday": beep and listen
                log("wake")
                return message("wake", "Yes?")
        if not heard:
            return message("error", "Didn't catch that, try again")
        log("you:", heard)
        answer = await ask(heard)
        log("friday:", answer)
    except GroqError as e:
        log(e)
        return message("error", str(e))
    return answer_stream(answer)


@app.get("/greet")
async def greet(request: Request):
    global history, last_talk
    check_token(request)
    history = [{"role": "assistant", "content": GREETING}]   # so "pretty good!" makes sense
    last_talk = time.time()
    if not greeting_audio.get(GREETING):   # cache only a voice that worked
        greeting_audio[GREETING] = b"".join([pcm async for pcm in spoken(GREETING)])
    return answer_stream(GREETING, greeting_audio[GREETING])


@app.get("/demo", response_class=HTMLResponse)
async def demo(request: Request, q: str = "Introduce yourself"):
    check_token(request)
    try:
        answer = await ask(q)
        pcm = b"".join([await speech(p) for p in pieces(answer)])
    except GroqError as e:
        return f"<h3>Groq said: {html.escape(str(e))}</h3>"
    buf = io.BytesIO()
    with wave.open(buf, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(OUT_RATE)
        w.writeframes(pcm)
    src = "data:audio/wav;base64," + base64.b64encode(buf.getvalue()).decode()
    return (f"<meta name=viewport content='width=device-width'>"
            f"<body style='font:18px sans-serif;max-width:40em;margin:2em auto;padding:0 1em'>"
            f"<p><b>You:</b> {html.escape(q)}</p><p><b>Friday:</b> {html.escape(answer)}</p>"
            f"<audio controls autoplay src='{src}'></audio>"
            f"<p style='color:#888'>Change <code>q=</code> in the address bar to ask something else.</p>")


@app.get("/last.wav")
async def last_wav(request: Request):
    """The last thing the ESP32 sent. Open it in a browser to hear what the mic captured."""
    check_token(request)
    try:
        with open(LAST_WAV, "rb") as f:
            return Response(f.read(), media_type="audio/wav")
    except FileNotFoundError:
        raise HTTPException(404, "No recording yet: talk to Friday first")