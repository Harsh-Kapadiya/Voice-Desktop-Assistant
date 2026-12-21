"""Self-check against a fake Groq (no key or internet needed):  python3 test_server.py"""
import json
import os
import struct

os.environ.setdefault("GROQ_API_KEY", "gsk_test")
os.environ.setdefault("DEVICE_TOKEN", "secret")

import httpx
from fastapi.testclient import TestClient

import server

heard = ""                     # what the fake Whisper "hears"
answers = []                   # queue of fake LLM replies (str, or dict for a raw message)
tts_inputs, chat_bodies = [], []
fail_next = None


def fake_wav(n_samples):       # 48 kHz mono, extra LIST chunk, streaming-style data size
    fmt = struct.pack("<HHIIHH", 1, 1, 48000, 96000, 2, 16)
    data = b"".join(struct.pack("<h", 300 * (i % 3)) for i in range(n_samples))   # 0,300,600 -> avg 300
    return (b"RIFF\xff\xff\xff\xffWAVE" + b"fmt " + struct.pack("<I", 16) + fmt
            + b"LIST" + struct.pack("<I", 5) + b"abcde\x00" + b"data\xff\xff\xff\xff" + data)


def groq(req: httpx.Request):
    global fail_next
    if fail_next:
        code, fail_next = fail_next, None
        return httpx.Response(code, json={"error": {"message": "Rate limit reached"}})
    path = req.url.path
    if path.endswith("/audio/transcriptions"):
        assert b"RIFF" in req.content and b"whisper-large-v3-turbo" in req.content
        return httpx.Response(200, text=heard + "\n")
    if path.endswith("/chat/completions"):
        body = json.loads(req.content)
        chat_bodies.append(body)
        a = answers.pop(0)
        msg = a if isinstance(a, dict) else {"role": "assistant", "content": a}
        return httpx.Response(200, json={"choices": [{"message": msg}]})
    if path.endswith("/audio/speech"):
        body = json.loads(req.content)
        tts_inputs.append(body["input"])
        return httpx.Response(200, content=fake_wav(30 * len(body["input"])))
    return httpx.Response(404)


server.groq = httpx.AsyncClient(base_url="https://api.groq.com/openai/v1",
                                transport=httpx.MockTransport(groq))
c = TestClient(server.app)
H = {"X-Token": "secret"}


def talk(mode, said):
    global heard
    heard = said
    r = c.post(f"/talk?mode={mode}&rate=8000", content=b"\x00\x01" * 4000, headers=H)
    assert r.status_code == 200, r.text
    kind, text, audio = r.content.split(b"\n", 2)
    return kind.decode(), text.decode(), audio


# pieces(): every chunk fits Orpheus with the mood tag, nothing lost, sentence breaks preferred
long = ("The sun is a star. " * 12 + "Supercalifragilisticexpialidocious " * 9).strip()
ps = server.pieces(long)
assert all(len(server.TTS_MOOD + p) <= 200 for p in ps) and " ".join(ps).split() == long.split()
assert ps[0].endswith("star.")
assert server.pieces("") == [] and server.pieces("Hi there.") == ["Hi there."]

# wav -> 16 kHz PCM: 3 samples averaged into 1
pcm = server.wav_to_pcm(fake_wav(3000))
assert len(pcm) == 2000 and set(struct.unpack("<1000h", pcm)) == {300}

assert c.get("/").status_code == 200
assert c.post("/talk", content=b"x").status_code == 401
assert c.post("/talk", content=b"x", headers={"X-Token": "wrong"}).status_code == 401

assert talk("wake", "So what's for dinner?") == ("ignore", "", b"")
assert talk("wake", "Hey Friday.") == ("wake", "Yes?", b"")
assert talk("wake", "Fri day!")[0] == "wake"

# a long answer is split for the voice, streamed in order, and cleaned for the OLED
answers.append("Sure! **Light** travels fast — about 300,000 km per second. " * 5)
kind, text, audio = talk("wake", "Friday, how fast is light?")
assert kind == "answer" and "**" not in text and "—" not in text and text.isascii()
assert len(tts_inputs) == len(server.pieces(text)) >= 2 and all(len(t) <= 200 for t in tts_inputs)
assert len(audio) == sum(2 * (30 * len(t) // 3) for t in tts_inputs)
assert chat_bodies[-1]["messages"][-1]["content"] == "how fast is light?"

# follow-up remembers the previous turn
answers.append("Yes, light is faster than sound.")
talk("ask", "Is that faster than sound?")
roles = [m["role"] for m in chat_bodies[-1]["messages"]]
assert roles == ["system", "user", "assistant", "user"]

# greeting: voice made once, then cached; resets the conversation to the greeting
n = len(tts_inputs)
for _ in range(2):
    r = c.get("/greet", headers=H)
    kind, text, audio = r.content.split(b"\n", 2)
    assert kind == b"answer" and text.decode() == server.GREETING and len(audio) > 0
assert len(tts_inputs) == n + 1
answers.append("Glad to hear it!")
talk("ask", "Pretty good")
assert [m["role"] for m in chat_bodies[-1]["messages"]] == ["system", "assistant", "user"]

# Groq errors come back as an "error" message the ESP32 can show
fail_next = 429
assert talk("ask", "Hello") == ("error", "Error 429: Rate limit reached", b"")

# smart-home tool loop: model calls a tool, gets the result, then answers
calls = []
async def set_device(device, state):
    calls.append((device, state))
    return f"{device} is now {state}"
server.TOOLS["set_device"] = ({"name": "set_device", "parameters": {"type": "object"}}, set_device)
answers.append({"role": "assistant", "content": None, "tool_calls": [
    {"id": "t1", "type": "function", "function": {"name": "set_device", "arguments": '{"device": "fan", "state": "off"}'}}]})
answers.append("Done, the fan is off.")
assert talk("ask", "Turn off the fan")[1] == "Done, the fan is off."
assert calls == [("fan", "off")] and chat_bodies[-1]["messages"][-1] == {
    "role": "tool", "tool_call_id": "t1", "content": "fan is now off"}
assert chat_bodies[-1]["tools"][0]["function"]["name"] == "set_device"
server.TOOLS.clear()

# memory is forgotten after a quiet spell
server.last_talk -= server.MEMORY_MINUTES * 60 + 1
answers.append("Hi!")
talk("ask", "Hello again")
assert [m["role"] for m in chat_bodies[-1]["messages"]] == ["system", "user"]

# browser demo page plays the answer
answers.append("I am Friday, your desk buddy.")
r = c.get("/demo?token=secret&q=Who are you")
assert r.status_code == 200 and "data:audio/wav;base64," in r.text and "desk buddy" in r.text

print("ALL SERVER TESTS PASSED")
