#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成几个唤醒应答候选（只出 WAV 预览，不写固件头）"""
import base64, io, json, os, ssl, sys, urllib.request, wave
import numpy as np

URL = "https://dashscope.aliyuncs.com/api/v1/services/aigc/multimodal-generation/generation"
MODEL, VOICE = "qwen3-tts-flash", "Cherry"
HOME = r"E:\work\amyai"
OUT = os.path.join(HOME, "tools", "prompt_preview")

CANDIDATES = [
    ("我在呢", 1.0),
    ("在呢", 1.0),
    ("哎，我在", 1.0),
    ("我在呢", 0.9),
    ("嗯，我在", 1.0),
]


def key():
    for line in open(os.path.join(HOME, "sdkconfig"), encoding="utf-8"):
        if line.startswith("CONFIG_AMYAI_TTS_API_KEY="):
            return line.split("=", 1)[1].strip().strip('"')
    sys.exit("no key")


def synth(text, rate, k):
    body = {"model": MODEL,
            "input": {"text": text, "voice": VOICE, "language_type": "Chinese"},
            "parameters": {"speech_rate": rate}}
    req = urllib.request.Request(URL, data=json.dumps(body, ensure_ascii=False).encode(),
                                 headers={"Authorization": "Bearer " + k,
                                          "Content-Type": "application/json"}, method="POST")
    ctx = ssl.create_default_context()
    with urllib.request.urlopen(req, timeout=60, context=ctx) as r:
        resp = json.loads(r.read().decode())
    audio = resp.get("output", {}).get("audio", {})
    if audio.get("data"):
        return base64.b64decode(audio["data"])
    with urllib.request.urlopen(audio["url"], timeout=60, context=ctx) as r:
        return r.read()


def to_pcm(wav):
    with wave.open(io.BytesIO(wav)) as w:
        ch, rate, n = w.getnchannels(), w.getframerate(), w.getnframes()
        raw = w.readframes(n)
    x = np.frombuffer(raw, dtype=np.int16).astype(np.float32)
    if ch > 1:
        x = x.reshape(-1, ch).mean(axis=1)
    return x / 32768.0, rate


def trim(x, sr, db=-32):
    th = 10 ** (db / 20) * np.max(np.abs(x))
    loud = np.flatnonzero(np.abs(x) > th)
    return x[max(0, loud[0] - int(sr * 0.025)):min(len(x), loud[-1] + int(sr * 0.12))]


def save(x, sr, name):
    x = trim(x, sr)
    peak = np.max(np.abs(x))
    if peak > 0:
        x = x / peak * 0.85
    pcm = np.clip(np.round(x * 32767), -32768, 32767).astype(np.int16)
    p = os.path.join(OUT, name)
    with wave.open(p, "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(sr)
        w.writeframes(pcm.tobytes())
    print(f"{name}: {len(pcm)/sr:.2f}s")


def main():
    os.makedirs(OUT, exist_ok=True)
    k = key()
    for i, (text, rate) in enumerate(CANDIDATES, 1):
        x, sr = to_pcm(synth(text, rate, k))
        save(x, sr, f"cand{i}_{text}_{rate}.wav")


if __name__ == "__main__":
    main()
