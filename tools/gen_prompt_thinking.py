#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
生成"让我想想"提示音（本地 PCM），用于：需要新建连接去请求新内容（笑话/故事）时，
先播 ~0.5 秒的应答，避免用户以为设备没听到而重复说一遍。

用法：
    python tools/gen_prompt_thinking.py

输出：main/prompt_thinking.h（16kHz / 单声道 / 16bit）
"""
import asyncio
import os
import sys

import numpy as np
import soundfile as sf

try:
    import edge_tts
except ImportError:
    sys.exit("请先安装：pip install edge-tts soundfile numpy")

VOICE = "zh-CN-XiaoxiaoNeural"
TEXT = "让我想想"
RATE = "+0%"          # 稍快，整体控制在 0.5 秒左右
OUT_RATE = 16000       # 固件统一 16k
PEAK = 0.85
FADE_MS = 8
TRIM_DB = -32

HERE = os.path.dirname(os.path.abspath(__file__))
HEADER = os.path.join(os.path.dirname(HERE), "main", "prompt_thinking.h")


async def synth(text, voice, rate, mp3_path):
    await edge_tts.Communicate(text, voice, rate=rate).save(mp3_path)


def resample_linear(x, sr_in, sr_out):
    if sr_in == sr_out:
        return x
    n_out = int(round(len(x) * sr_out / sr_in))
    idx = np.linspace(0.0, len(x) - 1, n_out)
    return np.interp(idx, np.arange(len(x)), x).astype(np.float32)


def trim_silence(x, sr, threshold_db):
    thresh = 10.0 ** (threshold_db / 20.0) * np.max(np.abs(x))
    loud = np.flatnonzero(np.abs(x) > thresh)
    if len(loud) == 0:
        return x
    pad = int(sr * 0.025)
    return x[max(0, loud[0] - pad):min(len(x), loud[-1] + pad)]


def fade(x, sr, ms):
    n = int(sr * ms / 1000)
    if n * 2 >= len(x):
        return x
    ramp = np.linspace(0.0, 1.0, n, dtype=np.float32)
    y = x.copy()
    y[:n] *= ramp
    y[-n:] *= ramp[::-1]
    return y


def write_header(pcm, sr, text, voice):
    lines = [
        "#pragma once",
        "#include <cstddef>",
        "#include <cstdint>",
        "",
        f"// 由 edge-tts（{voice}）合成的「{text}」，已裁剪静音并归一化",
        f"// 采样率 {sr}Hz，单声道，16bit",
        f"constexpr int kPromptThinkRate = {sr};",
        f"constexpr size_t kPromptThinkLen = {len(pcm)};",
        "static const int16_t kPromptThink[] = {",
    ]
    for i in range(0, len(pcm), 16):
        lines.append("    " + ",".join(str(int(v)) for v in pcm[i:i + 16]) + ",")
    lines.append("};")
    lines.append("")
    with open(HEADER, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))
    print(f"已写入 {HEADER}")
    print(f"  样本数 {len(pcm)}，时长 {len(pcm) / sr:.2f}s")


def main():
    mp3 = os.path.join(HERE, "prompt_thinking_raw.mp3")
    if not os.path.exists(mp3):
        print(f"合成中：{TEXT} / {VOICE} ...")
        asyncio.run(synth(TEXT, VOICE, RATE, mp3))
    data, sr = sf.read(mp3, dtype="float32", always_2d=True)
    x = data.mean(axis=1)
    print(f"原始：{len(x)} 样本 @ {sr}Hz")

    x = resample_linear(x, sr, OUT_RATE)
    x = trim_silence(x, OUT_RATE, TRIM_DB)
    x = fade(x, OUT_RATE, FADE_MS)
    peak = np.max(np.abs(x))
    if peak > 0:
        x = x / peak * PEAK
    pcm = np.clip(np.round(x * 32767.0), -32768, 32767).astype(np.int16)

    sf.write(os.path.join(HERE, "prompt_thinking_preview.wav"), pcm, OUT_RATE, subtype="PCM_16")
    write_header(pcm, OUT_RATE, TEXT, VOICE)


if __name__ == "__main__":
    main()
