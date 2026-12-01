#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
用百炼 qwen3-tts（Cherry 音色）重新生成本地提示音，和在线回复音色统一。

只覆盖这两条（其余已经是百炼音色）：
    prompt_zai_de.h    「在的」
    prompt_thinking.h  「让我想想」

用法：
    python tools/gen_prompt_bailian.py
"""
import base64
import io
import json
import os
import ssl
import sys
import urllib.request
import wave

import numpy as np

URL = "https://dashscope.aliyuncs.com/api/v1/services/aigc/multimodal-generation/generation"
MODEL = "qwen3-tts-flash"
VOICE = "Cherry"
SPEECH_RATE = 0.8           # 和固件 CONFIG_AMYAI_TTS_RATE_PCT=80 保持一致

HOME = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SDKCONFIG = os.path.join(HOME, "sdkconfig")

PEAK = 0.85
FADE_MS = 8
TRIM_DB = -32
OUT_RATE = 24000            # 和 TTS 回复一致：设备端已加抗混叠，走同一条重采样路径，音色才统一


def api_key():
    for line in open(SDKCONFIG, encoding="utf-8"):
        if line.startswith("CONFIG_AMYAI_TTS_API_KEY="):
            return line.split("=", 1)[1].strip().strip('"')
    sys.exit("sdkconfig 里没有 CONFIG_AMYAI_TTS_API_KEY")


def synth(text, key, rate=SPEECH_RATE):
    body = {
        "model": MODEL,
        "input": {"text": text, "voice": VOICE, "language_type": "Chinese"},
        "parameters": {"speech_rate": rate},
    }
    req = urllib.request.Request(
        URL,
        data=json.dumps(body, ensure_ascii=False).encode("utf-8"),
        headers={"Authorization": "Bearer " + key, "Content-Type": "application/json"},
        method="POST",
    )
    ctx = ssl.create_default_context()
    with urllib.request.urlopen(req, timeout=60, context=ctx) as r:
        resp = json.loads(r.read().decode("utf-8"))
    data = resp.get("output", {}).get("audio", {}).get("data")
    url = resp.get("output", {}).get("audio", {}).get("url")
    if data:
        return base64.b64decode(data)
    if url:
        # 非流式返回的是 OSS 链接，直接下载
        with urllib.request.urlopen(url, timeout=60, context=ctx) as r:
            return r.read()
    sys.exit("返回里没有音频：" + json.dumps(resp, ensure_ascii=False)[:400])


def to_pcm(wav_bytes):
    with wave.open(io.BytesIO(wav_bytes), "rb") as w:
        ch, width, rate, n = w.getnchannels(), w.getsampwidth(), w.getframerate(), w.getnframes()
        raw = w.readframes(n)
    if width != 2:
        sys.exit(f"不是 16bit PCM（width={width}）")
    x = np.frombuffer(raw, dtype=np.int16).astype(np.float32)
    if ch > 1:
        x = x.reshape(-1, ch).mean(axis=1)
    return x / 32768.0, rate


def resample(x, sr_in, sr_out):
    """带抗混叠的重采样。
    直接线性插值把 24k 降到 16k 时，8kHz 以上的成分会折返成杂音（设备上听着发刺）。
    这里先做一次加窗 sinc 低通，再插值。"""
    if sr_in == sr_out:
        return x
    if sr_out < sr_in:
        cutoff = 0.45 * sr_out / sr_in      # 归一化截止（留一点过渡带）
        taps = 63
        n = np.arange(taps) - (taps - 1) / 2.0
        h = np.sinc(2.0 * cutoff * n) * np.hamming(taps)
        h = h / np.sum(h)
        x = np.convolve(x, h, mode="same").astype(np.float32)
    n_out = int(round(len(x) * sr_out / sr_in))
    idx = np.linspace(0.0, len(x) - 1, n_out)
    return np.interp(idx, np.arange(len(x)), x).astype(np.float32)


def trim_silence(x, sr, db):
    """裁掉首尾静音。尾部要多留一点：语速快时最后一个字（比如「在的」的「的」）
    能量衰减很快，只留 25ms 会把尾音削掉，听起来像被截断。"""
    thresh = 10.0 ** (db / 20.0) * np.max(np.abs(x))
    loud = np.flatnonzero(np.abs(x) > thresh)
    if len(loud) == 0:
        return x
    pad_head = int(sr * 0.025)    # 开头留 25ms
    pad_tail = int(sr * 0.120)    # 结尾留 120ms，保住尾音
    return x[max(0, loud[0] - pad_head):min(len(x), loud[-1] + pad_tail)]


def fade(x, sr, ms):
    n = int(sr * ms / 1000)
    if n * 2 >= len(x):
        return x
    ramp = np.linspace(0.0, 1.0, n, dtype=np.float32)
    y = x.copy()
    y[:n] *= ramp
    y[-n:] *= ramp[::-1]
    return y


def write_header(path, prefix, pcm, sr, text, comment):
    lines = [
        "#pragma once",
        "#include <cstddef>",
        "#include <cstdint>",
        "",
        f"// {comment}",
        f"// 采样率 {sr}Hz，单声道，16bit（百炼 qwen3-tts / {VOICE} 音色，与在线回复一致）",
        f"constexpr int kPrompt{prefix}Rate = {sr};",
        f"constexpr size_t kPrompt{prefix}Len = {len(pcm)};",
        f"static const int16_t kPrompt{prefix}[] = {{",
    ]
    for i in range(0, len(pcm), 16):
        lines.append("    " + ",".join(str(int(v)) for v in pcm[i:i + 16]) + ",")
    lines.append("};")
    lines.append("")
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))
    print(f"  已写入 {os.path.basename(path)}：{len(pcm)} 采样 @{sr}Hz（{len(pcm)/sr:.2f}s）")


def build(text, prefix, header_name, comment, key, rate=SPEECH_RATE):
    print(f"合成「{text}」…")
    wav = synth(text, key, rate)
    x, sr = to_pcm(wav)
    print(f"  原始：{len(x)} 采样 @{sr}Hz")
    x = resample(x, sr, OUT_RATE)
    x = trim_silence(x, OUT_RATE, TRIM_DB)
    x = fade(x, OUT_RATE, FADE_MS)
    peak = np.max(np.abs(x))
    if peak > 0:
        x = x / peak * PEAK
    pcm = np.clip(np.round(x * 32767.0), -32768, 32767).astype(np.int16)
    write_header(os.path.join(HOME, "main", header_name), prefix, pcm, OUT_RATE, text, comment)
    # 同时输出 WAV 预览，方便在电脑上先试听
    prev_dir = os.path.join(HOME, "tools", "prompt_preview")
    os.makedirs(prev_dir, exist_ok=True)
    wav_path = os.path.join(prev_dir, f"{prefix}_{text}.wav")
    with wave.open(wav_path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(OUT_RATE)
        w.writeframes(pcm.tobytes())
    print(f"  预览：{wav_path}")


def main():
    key = api_key()
    build("我在呢", "ZaiDe", "prompt_zai_de.h", "「我在呢」——唤醒应答（语速 1.0，尾部留足）", key, 1.0)
    build("让我想想", "Think", "prompt_thinking.h", "「让我想想」——需要新内容时先给个反馈", key, 0.9)


if __name__ == "__main__":
    main()
