#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
音量播报「拼接法」素材生成（百炼 qwen3-tts / Cherry，语速 0.8，与在线 TTS 一致）。

中文数字拆成 22 段片段：
    零 / 一..九 / 十 / 二十..九十 / 一百
    0            -> 零
    1..9         -> 一..九
    10           -> 十
    11..19       -> 十 + 个位
    20..90       -> 整十
    21..99       -> 整十 + 个位
    100          -> 一百
再加两个前缀：「当前音量是百分之」「音量已调到百分之」（播放时前缀+数字段拼成一句）

用法（需要 numpy + 能联网）：
    python tools/gen_volume_prompts.py [--out DIR] [--rate 16000] [--bin PATH]
输出：
    tools/volume_preview/        试听 WAV
    tools/volume_prompts.bin     固件素材包（烧到 storage 分区，偏移 0xA20000）：
        esptool --chip esp32s3 --port COMx write_flash 0xA20000 tools/volume_prompts.bin
"""
import argparse
import os
import struct
import sys
import wave
import zlib

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gen_prompt_bailian import (PEAK, SPEECH_RATE, TRIM_DB, api_key, fade,
                                resample, synth, to_pcm)

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

PREFIX_QUERY = "当前音量是百分之"
PREFIX_SET = "音量已调到百分之"
DIGITS = ["零", "一", "二", "三", "四", "五", "六", "七", "八", "九"]
TENS = {20: "二十", 30: "三十", 40: "四十", 50: "五十",
        60: "六十", 70: "七十", 80: "八十", 90: "九十"}
HUNDRED = "一百"

# 索引约定（固件 volume_prompt.cpp 的 kIdx* 必须与之一致）
#   0 当前音量是百分之 / 1 音量已调到百分之
#   2..11 零..九 / 12 十 / 13..20 二十..九十 / 21 一百
CLIPS = [PREFIX_QUERY, PREFIX_SET] + DIGITS + ["十"] + list(TENS.values()) + [HUNDRED]

BIN_MAGIC = 0x564F4C50   # "VOLP"
BIN_VERSION = 2          # 2: magic fmt rate count asset_ver total_bytes crc32 + 索引 + PCM
#   头部 28 字节：
#     0 magic / 4 fmt(=2) / 8 rate / 12 count / 16 asset_version /
#     20 total_bytes / 24 crc32(索引 + PCM)
#   索引 count × {offset_bytes(4), samples(4)}，offset 从槽位起始算
#   OTA 素材分区 layout（固件 volume_prompt.cpp）：两个 1MB 槽位 0x0 / 0x100000


def trim(x, sr, head_ms=20, tail_ms=60):
    """裁掉首尾静音；数字段之间要拼接，尾部留短一点（60ms）。"""
    same = x
    thresh = 10.0 ** (TRIM_DB / 20.0) * float(np.max(np.abs(same)))
    loud = np.flatnonzero(np.abs(same) > thresh)
    if len(loud) == 0:
        return same
    head = max(0, loud[0] - int(sr * head_ms / 1000))
    tail = min(len(same), loud[-1] + int(sr * tail_ms / 1000))
    return same[head:tail]


def save_wav(path, pcm, sr):
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(sr)
        w.writeframes(pcm.tobytes())


def num_parts(n):
    if n == 0:
        return [DIGITS[0]]
    if n == 100:
        return [HUNDRED]
    if n < 10:
        return [DIGITS[n]]
    if n == 10:
        return ["十"]
    if n < 20:
        return ["十", DIGITS[n - 10]]
    tens = (n // 10) * 10
    if n % 10 == 0:
        return [TENS[tens]]
    return [TENS[tens], DIGITS[n % 10]]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=os.path.join(ROOT, "tools", "volume_preview"))
    ap.add_argument("--rate", type=int, default=16000)
    ap.add_argument("--bin", default=os.path.join(ROOT, "tools", "volume_prompts.bin"),
                    help="输出给固件用素材的二进制（默认 tools/volume_prompts.bin）")
    ap.add_argument("--version", type=int, default=1,
                    help="素材版本号（OTA 比较用；重新生成素材时 +1）")
    ap.add_argument("--from-clips", default="",
                    help="不联网合成，直接从已有 WAV 片段目录打包（文件名同 CLIPS）")
    args = ap.parse_args()
    out_dir = args.out
    clip_dir = os.path.join(out_dir, "clips")
    os.makedirs(clip_dir, exist_ok=True)

    pcm = {}
    if args.from_clips:
        print(f"从已有片段打包：{args.from_clips}")
        for text in CLIPS:
            with wave.open(os.path.join(args.from_clips, f"{text}.wav"), "rb") as w:
                if w.getnchannels() != 1 or w.getsampwidth() != 2 or w.getframerate() != args.rate:
                    sys.exit(f"{text}.wav 不是 {args.rate}Hz 单声道 16bit")
                pcm[text] = np.frombuffer(w.readframes(w.getnframes()), dtype=np.int16)
    else:
        key = api_key()
        raw = {}
        for i, text in enumerate(CLIPS):
            print(f"[{i + 1}/{len(CLIPS)}] 合成「{text}」…")
            wav = synth(text, key, SPEECH_RATE)
            x, sr = to_pcm(wav)
            x = resample(x, sr, args.rate)
            x = trim(x, args.rate)
            x = fade(x, args.rate, 8)
            raw[text] = x
            print(f"    {len(x) / args.rate:.2f}s")

        # 所有片段用同一个增益，保持相对响度一致（避免「一」被单独拉得很响）
        peak = max(float(np.max(np.abs(x))) for x in raw.values())
        gain = (PEAK / peak) if peak > 0 else 1.0
        for text, x in raw.items():
            p = np.clip(np.round(x * gain * 32767.0), -32768, 32767).astype(np.int16)
            pcm[text] = p
            save_wav(os.path.join(clip_dir, f"{text}.wav"), p, args.rate)

    total = sum(len(p) for p in pcm.values())
    print(f"片段合计 {total} 采样 @{args.rate}Hz = {total * 2 / 1024 / 1024:.2f} MB")

    # ---- 固件素材二进制（v2，烧到 storage 分区槽位）----
    count = len(CLIPS)
    header_size = 28 + count * 8
    entries = []
    data = bytearray()
    cursor = header_size
    for text in CLIPS:
        p = pcm[text]
        entries.append((cursor, len(p)))
        data.extend(p.astype("<i2").tobytes())
        cursor += len(p) * 2
    body = bytearray()
    for off, n in entries:
        body += struct.pack("<II", off, n)
    body += data
    crc = zlib.crc32(bytes(body)) & 0xFFFFFFFF
    total_bytes = header_size + len(data)
    blob = bytearray()
    blob += struct.pack("<IIIIIII", BIN_MAGIC, BIN_VERSION, args.rate, count,
                        args.version, total_bytes, crc)
    blob += body
    with open(args.bin, "wb") as f:
        f.write(blob)
    print(f"写入素材二进制：{args.bin}（{len(blob) / 1024:.1f} KB，{count} 段，"
          f"版本 v{args.version}，CRC 0x{crc:08x}）")

    def num_pcm(n):
        return np.concatenate([pcm[t] for t in num_parts(n)])

    sil = np.zeros(int(args.rate * 0.35), dtype=np.int16)

    # 试听 1：0~100 每个数字单独念（拼「整十+个位」，听接缝自然不自然）
    seq = []
    for n in range(0, 101):
        seq.append(num_pcm(n))
        seq.append(sil)
    save_wav(os.path.join(out_dir, "试听_数字0到100.wav"), np.concatenate(seq), args.rate)

    # 试听 2：完整句子示例
    samples = [10, 15, 20, 26, 50, 66, 80, 99, 100]
    gap = np.zeros(int(args.rate * 0.5), dtype=np.int16)
    for name, prefix in (("试听_查询示例.wav", PREFIX_QUERY),
                         ("试听_设置示例.wav", PREFIX_SET)):
        seq = []
        for n in samples:
            seq.append(pcm[prefix])
            seq.append(num_pcm(n))
            seq.append(gap)
        save_wav(os.path.join(out_dir, name), np.concatenate(seq), args.rate)

    print(f"输出目录：{out_dir}")


if __name__ == "__main__":
    main()
