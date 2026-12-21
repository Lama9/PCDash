#!/usr/bin/env python3
"""
PCDash 串口 MP3 模式多方言/多语种 TTS 语音包生成器。

功能：
1. 读取 voices.json，并发调用 edge-tts 生成高拟真多音色/方言/多语种原始语音。
2. 内置高质量暖音合成器，生成 3 首极简防社死提示音 (00001~00003.mp3) 及 3 段前奏音效。
3. 使用 ffmpeg 对小喇叭 (8Ω 1W) 针对性调音：高通去低频破音、去首尾静音、EBU R128 响度归一化、去冗余 ID3 标签。
4. 同时输出两份独立语音包供对比：
   - pack_plain/       纯人声直出 + 极简防社死音效
   - pack_with_chime/  前奏叮咚/水滴/警报提示音 + 人声 + 极简防社死音效
5. 自动同步更新 docs/MP3语音提示词库.md 文档。
"""

from __future__ import annotations

import argparse
import asyncio
import datetime as dt
import json
import math
import shutil
import struct
import subprocess
import sys
import tempfile
import wave
from pathlib import Path
from typing import Any

import edge_tts

SAMPLE_RATE = 24000
MAX_CONCURRENCY = 3
MAX_RETRIES = 3

SCENE_LABELS = {
    "success": "成功 / 任务完成 (绿灯)",
    "busy": "开始工作 / 思考中 (黄灯)",
    "alarm": "告警 / 报错 / 需介入 (红灯)",
}


def check_ffmpeg() -> str:
    """检查系统 PATH 中是否存在 ffmpeg，返回可执行文件路径。"""
    ffmpeg_bin = shutil.which("ffmpeg")
    if not ffmpeg_bin:
        print(
            "[错误] 未检测到 ffmpeg！请先安装 ffmpeg 并将其加入系统 PATH。",
            file=sys.stderr,
        )
        sys.exit(1)
    return ffmpeg_bin


def _render_tone_samples(
    freq_start: float,
    freq_end: float,
    duration_s: float,
    volume: float = 0.45,
    attack_s: float = 0.008,
    decay_power: float = 1.6,
    harmonic2: float = 0.18,
    harmonic3: float = 0.06,
) -> list[float]:
    """合成带包络和谐波的暖色调音符采样，避免机械方波和爆音。"""
    total = int(SAMPLE_RATE * duration_s)
    if total <= 0:
        return []
    attack_n = max(1, int(SAMPLE_RATE * attack_s))
    release_tail_n = max(1, int(SAMPLE_RATE * 0.015))
    samples: list[float] = []
    phase = 0.0

    for i in range(total):
        t = i / total
        freq = freq_start + (freq_end - freq_start) * t
        phase += 2.0 * math.pi * freq / SAMPLE_RATE

        # 基频 + 2/3次柔和泛音（模拟马林巴木琴/铃声质感）
        wave_val = (
            math.sin(phase)
            + harmonic2 * math.sin(2.0 * phase)
            + harmonic3 * math.sin(3.0 * phase)
        )
        norm = 1.0 + harmonic2 + harmonic3
        wave_val /= norm

        # ADSR 指数衰减包络 + 起止平滑防爆音
        if i < attack_n:
            env = i / attack_n
        else:
            rem = (total - i) / max(1, total - attack_n)
            env = max(0.0, rem) ** decay_power

        if total - i < release_tail_n:
            env *= (total - i) / release_tail_n

        samples.append(wave_val * volume * env)

    return samples


def _silence_samples(duration_s: float) -> list[float]:
    """生成指定时长的静音采样。"""
    return [0.0] * max(0, int(SAMPLE_RATE * duration_s))


def _mix_overlap(
    base: list[float], overlay: list[float], offset_s: float
) -> list[float]:
    """将两段采样按起始偏移混音叠加（自然混响/连音感）。"""
    offset = max(0, int(SAMPLE_RATE * offset_s))
    need_len = max(len(base), offset + len(overlay))
    out = list(base) + [0.0] * (need_len - len(base))
    for i, val in enumerate(overlay):
        out[offset + i] += val
    # 软限幅防止叠加溢出现象
    return [max(-0.95, min(0.95, x)) for x in out]


def _write_wav(path: Path, samples: list[float]) -> None:
    """将 [-1.0, 1.0] 浮点采样写入 16-bit PCM 单声道 WAV 文件。"""
    pcm = bytearray()
    for s in samples:
        clamped = max(-1.0, min(1.0, s))
        pcm.extend(struct.pack("<h", int(clamped * 32767)))

    with wave.open(str(path), "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(SAMPLE_RATE)
        wf.writeframes(bytes(pcm))


def build_synth_assets(tmp_dir: Path) -> dict[str, Path]:
    """生成极简防社死音效 WAV 与三类场景前奏 WAV。"""
    assets: dict[str, Path] = {}

    # 1. 前奏：成功叮咚 (C6 -> E6 -> G6 轻快柔和泛音三连音, ~0.28s)
    c6 = _render_tone_samples(1046.5, 1046.5, 0.14, volume=0.42, decay_power=2.0)
    e6 = _render_tone_samples(1318.5, 1318.5, 0.14, volume=0.44, decay_power=2.0)
    g6 = _render_tone_samples(1568.0, 1568.0, 0.16, volume=0.48, decay_power=1.8)
    chime_ok = _mix_overlap(c6, e6, 0.065)
    chime_ok = _mix_overlap(chime_ok, g6, 0.13)
    p_chime_ok = tmp_dir / "chime_success.wav"
    _write_wav(p_chime_ok, chime_ok)
    assets["chime_success"] = p_chime_ok

    # 2. 前奏：工作轻触 (水滴上滑音, ~0.11s)
    chime_busy = _render_tone_samples(
        820.0, 1380.0, 0.11, volume=0.40, attack_s=0.006, decay_power=1.7, harmonic2=0.12, harmonic3=0.0
    )
    p_chime_busy = tmp_dir / "chime_busy.wav"
    _write_wav(p_chime_busy, chime_busy)
    assets["chime_busy"] = p_chime_busy

    # 3. 前奏：告警双嘟 (~0.30s)
    b1 = _render_tone_samples(1100.0, 1100.0, 0.09, volume=0.48, decay_power=1.1, harmonic2=0.25, harmonic3=0.10)
    b2 = _render_tone_samples(1420.0, 1420.0, 0.15, volume=0.52, decay_power=1.2, harmonic2=0.25, harmonic3=0.10)
    chime_alarm = b1 + _silence_samples(0.045) + b2
    p_chime_alarm = tmp_dir / "chime_alarm.wav"
    _write_wav(p_chime_alarm, chime_alarm)
    assets["chime_alarm"] = p_chime_alarm

    # 4. 防社死极简成功音 00001 (~0.45s): 清脆圆润双音叮咚
    s_ding = _render_tone_samples(1046.5, 1046.5, 0.22, volume=0.45, decay_power=2.2)
    s_dong = _render_tone_samples(1568.0, 1568.0, 0.34, volume=0.50, decay_power=1.9)
    beep_ok = _mix_overlap(s_ding, s_dong, 0.115)
    p_beep_ok = tmp_dir / "beep_00001.wav"
    _write_wav(p_beep_ok, beep_ok)
    assets["beep_1"] = p_beep_ok

    # 5. 防社死极简工作音 00002 (~0.18s): 轻柔水滴确认声
    beep_busy = _render_tone_samples(
        760.0, 1180.0, 0.18, volume=0.42, attack_s=0.008, decay_power=1.8, harmonic2=0.14, harmonic3=0.03
    )
    p_beep_busy = tmp_dir / "beep_00002.wav"
    _write_wav(p_beep_busy, beep_busy)
    assets["beep_2"] = p_beep_busy

    # 6. 防社死极简告警音 00003 (~1.38s): 3 轮急促双嘟告警
    a_low = _render_tone_samples(960.0, 960.0, 0.10, volume=0.48, decay_power=1.1, harmonic2=0.22, harmonic3=0.08)
    a_high = _render_tone_samples(1280.0, 1280.0, 0.12, volume=0.52, decay_power=1.2, harmonic2=0.22, harmonic3=0.08)
    one_round = a_low + _silence_samples(0.06) + a_high
    beep_alarm = (
        one_round
        + _silence_samples(0.22)
        + one_round
        + _silence_samples(0.22)
        + one_round
        + _silence_samples(0.05)
    )
    p_beep_alarm = tmp_dir / "beep_00003.wav"
    _write_wav(p_beep_alarm, beep_alarm)
    assets["beep_3"] = p_beep_alarm

    return assets


def _run_ffmpeg(ffmpeg_bin: str, args: list[str]) -> None:
    """运行 ffmpeg 命令，失败时抛出包含 stderr 的异常。"""
    cmd = [ffmpeg_bin, "-hide_banner", "-loglevel", "error", "-y", *args]
    proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if proc.returncode != 0:
        raise RuntimeError(f"ffmpeg 执行失败 ({' '.join(cmd)}):\n{proc.stderr}")


def encode_beep_mp3(ffmpeg_bin: str, wav_path: Path, mp3_out: Path, sample_rate: int, bitrate: str) -> None:
    """将极简提示音 WAV 转码并响度统一为 CX-SP5T 兼容的无 ID3 MP3。"""
    _run_ffmpeg(
        ffmpeg_bin,
        [
            "-i", str(wav_path),
            "-af", "loudnorm=I=-14:TP=-1.5:LRA=11",
            "-ac", "1",
            "-ar", str(sample_rate),
            "-c:a", "libmp3lame",
            "-b:a", bitrate,
            "-write_xing", "0",
            "-id3v2_version", "0",
            str(mp3_out),
        ],
    )


async def synth_tts_raw(
    sem: asyncio.Semaphore, item: dict[str, Any], raw_path: Path
) -> None:
    """带并发控制与指数退避重试的 edge-tts 原始合成。"""
    track = item["track"]
    voice = item["voice"]
    rate = item.get("rate", "+0%")
    pitch = item.get("pitch", "+0Hz")
    text = item["text"]

    async with sem:
        last_err: Exception | None = None
        for attempt in range(1, MAX_RETRIES + 1):
            try:
                comm = edge_tts.Communicate(
                    text=text, voice=voice, rate=rate, pitch=pitch
                )
                await comm.save(str(raw_path))
                if not raw_path.exists() or raw_path.stat().st_size == 0:
                    raise RuntimeError("生成的原始音频文件为空")
                return
            except Exception as exc:  # noqa: BLE001
                last_err = exc
                wait_s = 2 ** (attempt - 1)
                print(
                    f"  [重试 {attempt}/{MAX_RETRIES}] {track:05d} ({voice}) 失败: {exc}，{wait_s}s 后重试..."
                )
                await asyncio.sleep(wait_s)

        raise RuntimeError(
            f"曲目 {track:05d} ({voice}) 在 {MAX_RETRIES} 次重试后仍失败: {last_err}"
        )


def process_audio_variants(
    ffmpeg_bin: str,
    raw_mp3: Path,
    chime_wav: Path,
    out_plain: Path,
    out_chime: Path,
    sample_rate: int,
    bitrate: str,
) -> None:
    """对单条 TTS 音频进行小喇叭优化，分别生成纯人声版与加前奏音效版。"""
    # Step 1: 纯人声版 — 高通滤波防小喇叭破音 + 裁去首尾静音 + 响度归一化
    af_plain = (
        "highpass=f=250,"
        "silenceremove=start_periods=1:start_threshold=-42dB:start_silence=0.02,"
        "areverse,"
        "silenceremove=start_periods=1:start_threshold=-45dB:start_silence=0.04,"
        "areverse,"
        "loudnorm=I=-14:TP=-1.5:LRA=11"
    )
    _run_ffmpeg(
        ffmpeg_bin,
        [
            "-i", str(raw_mp3),
            "-af", af_plain,
            "-ac", "1",
            "-ar", str(sample_rate),
            "-c:a", "libmp3lame",
            "-b:a", bitrate,
            "-write_xing", "0",
            "-id3v2_version", "0",
            str(out_plain),
        ],
    )

    # Step 2: 加前奏版 — 将场景前奏 WAV + 0.06s 微停顿 + 归一化后的人声 MP3 拼接
    filter_concat = (
        f"[0:a]aresample={sample_rate},aformat=channel_layouts=mono,loudnorm=I=-15:TP=-2.0:LRA=11[a0];"
        f"[1:a]aresample={sample_rate},aformat=channel_layouts=mono[a1];"
        f"[2:a]aresample={sample_rate},aformat=channel_layouts=mono[a2];"
        "[a0][a1][a2]concat=n=3:v=0:a=1[out]"
    )
    _run_ffmpeg(
        ffmpeg_bin,
        [
            "-i", str(chime_wav),
            "-f", "lavfi",
            "-t", "0.06",
            "-i", f"anullsrc=r={sample_rate}:cl=mono",
            "-i", str(out_plain),
            "-filter_complex", filter_concat,
            "-map", "[out]",
            "-ac", "1",
            "-ar", str(sample_rate),
            "-c:a", "libmp3lame",
            "-b:a", bitrate,
            "-write_xing", "0",
            "-id3v2_version", "0",
            str(out_chime),
        ],
    )


def export_markdown_doc(config: dict[str, Any], doc_path: Path) -> None:
    """根据 voices.json 生成/刷新符合仓库规范的中文词库说明书。"""
    today = dt.date.today().isoformat()
    voices: list[dict[str, Any]] = config.get("voices", [])

    lines: list[str] = [
        "# PCDash MP3 语音提示词库与制作说明",
        "",
        "> **变更记录**  ",
        f"> 日期：{today}  ",
        "> 修改模型：Gemini  ",
        "> 变更内容：建立基于 `edge-tts` 的三场景 24 条多方言/多语种 TTS 词库，生成纯人声与前奏叮咚双版本语音包，并配套防社死极简提示音。",
        "",
        "---",
        "",
        "## 一、 工作原理与随机播报流程",
        "",
        "ESP32 固件在 **模式 5（串口 MP3 模式）** 下，当 Claude Code（CC）工作状态发生关键跳变时，按以下流程驱动 CX-SP5T 模块播放语音：",
        "",
        "```mermaid",
        "flowchart TD",
        "    A[\"CC 状态跳变 (cc_led.ino)\"] --> B{判断目标场景}",
        "    B -->|busy/thinking → success/idle| S[\"NOTIFY_SUCCESS (成功)\"]",
        "    B -->|idle/off/success → busy/thinking| W[\"NOTIFY_BUSY (工作)\"]",
        "    B -->|任意 → alarm/error| E[\"NOTIFY_ALARM (告警)\"]",
        "    S & W & E --> F[\"audio_task 防抖与总开关检查\"]",
        "    F -->|audioEnabled == false| M[\"静音忽略\"]",
        "    F -->|mp3VoicePack == false (防社死)| BEEP[\"固定播放 00001 / 00002 / 00003.mp3\"]",
        "    F -->|mp3VoicePack == true (趣味语音包)| SHUF[\"Fisher-Yates 洗牌队列随机抽取<br/>(杜绝连续重复)\"]",
        "    SHUF -->|成功| T1[\"00101 ~ 001xx.mp3\"]",
        "    SHUF -->|工作| T2[\"00201 ~ 002xx.mp3\"]",
        "    SHUF -->|告警| T3[\"00301 ~ 003xx.mp3\"]",
        "    BEEP & T1 & T2 & T3 --> UART[\"UART2 (TX=35, RX=36)<br/>下发 CX-SP5T 0x07 选曲播放\"]",
        "```",
        "",
        "---",
        "",
        "## 二、 TF 卡编号规划与双版本对比包说明",
        "",
        "生成工具会在 `docs/audio_mp3/` 下输出两份完全独立的成品目录，每份均包含 **27 个 MP3 文件**（3 个极简音 + 24 个语音）：",
        "",
        "| 目录路径 | 内容风格 | 适用偏好 |",
        "| :--- | :--- | :--- |",
        "| `docs/audio_mp3/pack_plain/` | **纯人声直出版** + 极简音 `00001~00003.mp3` | 开口直接播报，干净利落不拖沓 |",
        "| `docs/audio_mp3/pack_with_chime/` | **前奏音效 + 人声版** + 极简音 `00001~00003.mp3` | 语音前先响 0.1~0.3s 叮咚/水滴/双嘟，抓取注意力更强 |",
        "",
        "### 根目录 5 位编号分段规范",
        "",
        "- `00001.mp3`：**防社死极简成功音**（双音清脆叮咚）",
        "- `00002.mp3`：**防社死极简工作音**（轻柔短促水滴）",
        "- `00003.mp3`：**防社死极简告警音**（3 轮急促双嘟告警）",
        "- `00101 ~ 001xx.mp3`：**成功 / 任务完成语音池**（默认 8 条：`00101` ~ `00108`）",
        "- `00201 ~ 002xx.mp3`：**开始工作 / 思考语音池**（默认 8 条：`00201` ~ `00208`）",
        "- `00301 ~ 003xx.mp3`：**告警 / 报错 / 需介入语音池**（默认 8 条：`00301` ~ `00308`）",
        "",
        "> [!NOTE]",
        "> **关于四川话（川普）音色的诚实说明：**  ",
        "> 经实测 `edge-tts` 免费公共端点当前已原生支持普通话、**东北话 (`zh-CN-liaoning-XiaobeiNeural`)**、**陕西话 (`zh-CN-shaanxi-XiaoniNeural`)**、**粤语 (`zh-HK-*`)**、**台湾腔 (`zh-TW-*`)**、**英语**、**日语**，但暂未开放独立的原生四川话发音人（不存在 `zh-CN-sichuan-*`）。  ",
        "> 因此本次词库中的川渝条目（`00103`、`00201`、`00303`）采用地道川渝方言词汇（“要得”、“巴适得板”、“安逸得很”、“搞起”、“遭不住”、“搞快点”）搭配高表现力音色与微调语速/音调来拟演；后续若接入商用 TTS 或本地语音克隆（如 CosyVoice / ChatTTS），只需替换对应 `00103.mp3` 等文件覆盖进 TF 卡即可，固件无需任何改动。",
        "",
        "---",
        "",
        "## 三、 完整 24 条提示语词库",
        "",
    ]

    for scene_key in ("success", "busy", "alarm"):
        scene_items = [v for v in voices if v["scene"] == scene_key]
        lines.append(f"### {SCENE_LABELS[scene_key]}（共 {len(scene_items)} 条）")
        lines.append("")
        lines.append("| 编号 | 文件名 | 方言/语种 | 音色 (`Voice`) | 语速 / 音调 | 提示文本 | 语义/风格说明 |")
        lines.append("| :---: | :--- | :--- | :--- | :---: | :--- | :--- |")
        for item in scene_items:
            t = item["track"]
            fname = f"`{t:05d}.mp3`"
            rp = f"`{item.get('rate', '+0%')}` / `{item.get('pitch', '+0Hz')}`"
            text_escaped = str(item["text"]).replace("|", "\\|")
            note_escaped = str(item.get("note", "")).replace("|", "\\|")
            lines.append(
                f"| `{t}` | {fname} | {item['lang_tag']} | `{item['voice']}` | {rp} | {text_escaped} | {note_escaped} |"
            )
        lines.append("")

    lines.extend(
        [
            "---",
            "",
            "## 四、 TF 卡烧录对比与串口指令速查",
            "",
            "### 1. 试听对比两套语音包",
            "1. 将 CX-SP5T 通过 **Type-C 数据线**连接电脑（电脑会识别出 TF 卡移动磁盘，**注意：拷完试听运行前必须拔掉 Type-C**，否则模块锁定在下载模式不会发声）。",
            "2. 清空 TF 卡根目录后，先将 `docs/audio_mp3/pack_with_chime/` 下的全部 **27 个 `.mp3` 文件**直接拷贝到 TF 卡**根目录**下（如需测试纯人声版，再换拷 `pack_plain/` 覆盖即可）。",
            "3. 拔掉模块 Type-C，保留 5V 供电与 TX/RX 连线，在电脑串口监视器（115200 波特率）发送测试指令试听。",
            "",
            "### 2. 串口测试与模式控制指令",
            "",
            "| 串口指令 | 作用说明 | 示例 |",
            "| :--- | :--- | :--- |",
            "| `VOICE:1` / `VOICE:ON` | 开启趣味随机语音包模式（写入 EEPROM 持久化） | `VOICE:1` |",
            "| `VOICE:0` / `VOICE:OFF` | 切换为**防社死极简模式**（只播 `00001~00003.mp3` 滴答声） | `VOICE:0` |",
            "| `VOICECOUNT:ok,busy,alarm` | 设置各场景语音实际数量（若后续自己增删了 MP3 条数） | `VOICECOUNT:8,8,8` |",
            "| `PLAY:OK` / `PLAY:BUSY` / `PLAY:ALARM` | 按当前语音/防社死设置，立刻触发一次对应场景抽签试听 | `PLAY:OK` |",
            "| `PLAY:101` ~ `PLAY:308` | 直接点播指定编号的 5 位文件名 MP3（如单独试听川渝/东北话） | `PLAY:102` |",
            "| `VOL:0~30` | 实时调整并保存播报音量（推荐 `18~26`） | `VOL:25` |",
            "| `AUDIO:0` / `AUDIO:1` | 全局彻底静音 / 恢复发声 | `AUDIO:0` |",
            "",
        ]
    )

    doc_path.parent.mkdir(parents=True, exist_ok=True)
    doc_path.write_text("\n".join(lines), encoding="utf-8")
    print(f"[文档] 已更新提示词库文档: {doc_path}")


async def async_main(args: argparse.Namespace) -> None:
    ffmpeg_bin = check_ffmpeg()

    config_path = Path(args.config).resolve()
    out_root = Path(args.out).resolve()
    pack_plain_dir = out_root / "pack_plain"
    pack_chime_dir = out_root / "pack_with_chime"
    pack_plain_dir.mkdir(parents=True, exist_ok=True)
    pack_chime_dir.mkdir(parents=True, exist_ok=True)

    config = json.loads(config_path.read_text(encoding="utf-8"))
    sample_rate = int(config.get("sample_rate", SAMPLE_RATE))
    bitrate = str(config.get("bitrate", "128k"))
    all_voices: list[dict[str, Any]] = config.get("voices", [])

    only_tracks: set[int] | None = None
    if args.only:
        only_tracks = {int(x.strip()) for x in args.only.split(",") if x.strip()}
        target_voices = [v for v in all_voices if int(v["track"]) in only_tracks]
    else:
        target_voices = list(all_voices)

    with tempfile.TemporaryDirectory(prefix="pcdash_tts_") as tmp:
        tmp_dir = Path(tmp)
        print("[1/4] 正在合成高质量极简防社死音效与前奏音效...")
        assets = build_synth_assets(tmp_dir)

        # 生成防社死极简提示音 00001~00003.mp3，同时放入两个包中
        for idx in (1, 2, 3):
            if only_tracks is not None and idx not in only_tracks:
                continue
            wav_p = assets[f"beep_{idx}"]
            fname = f"{idx:05d}.mp3"
            encode_beep_mp3(ffmpeg_bin, wav_p, pack_plain_dir / fname, sample_rate, bitrate)
            shutil.copy2(pack_plain_dir / fname, pack_chime_dir / fname)
            print(f"  [极简] 已生成 {fname} -> pack_plain & pack_with_chime")

        if target_voices:
            print(f"[2/4] 正在并发调用 edge-tts 合成 {len(target_voices)} 条语音...")
            sem = asyncio.Semaphore(MAX_CONCURRENCY)
            raw_map: dict[int, Path] = {}
            tasks = []
            for item in target_voices:
                track = int(item["track"])
                raw_path = tmp_dir / f"raw_{track:05d}.mp3"
                raw_map[track] = raw_path
                tasks.append(synth_tts_raw(sem, item, raw_path))
            await asyncio.gather(*tasks)

            print("[3/4] 正在执行 ffmpeg 小喇叭优化与双版本打包...")
            for item in target_voices:
                track = int(item["track"])
                scene = str(item["scene"])
                chime_key = f"chime_{scene}"
                if chime_key not in assets:
                    raise ValueError(f"未知场景类型: {scene}")

                fname = f"{track:05d}.mp3"
                out_p = pack_plain_dir / fname
                out_c = pack_chime_dir / fname
                process_audio_variants(
                    ffmpeg_bin=ffmpeg_bin,
                    raw_mp3=raw_map[track],
                    chime_wav=assets[chime_key],
                    out_plain=out_p,
                    out_chime=out_c,
                    sample_rate=sample_rate,
                    bitrate=bitrate,
                )
                print(
                    f"  [完成] {fname} ({item['lang_tag']}): "
                    f"plain={out_p.stat().st_size}B | chime={out_c.stat().st_size}B"
                )
        else:
            print("[2/4] 未匹配到需要合成的 TTS 条目，跳过语音生成。")

    if not args.no_doc and args.export_doc:
        print("[4/4] 正在同步生成词库文档...")
        export_markdown_doc(config, Path(args.export_doc).resolve())
    else:
        print("[4/4] 已跳过文档导出。")

    print("\n✅ 全部语音包生成完成！")
    print(f"   - 纯人声版目录:   {pack_plain_dir}")
    print(f"   - 加前奏音效目录: {pack_chime_dir}")


def parse_args() -> argparse.Namespace:
    script_dir = Path(__file__).resolve().parent
    repo_root = script_dir.parent.parent

    parser = argparse.ArgumentParser(
        description="PCDash 多方言多语种 TTS 语音包生成工具"
    )
    parser.add_argument(
        "--config",
        default=str(script_dir / "voices.json"),
        help="台词配置文件路径 (默认: 同目录下 voices.json)",
    )
    parser.add_argument(
        "--out",
        default=str(repo_root / "docs" / "audio_mp3"),
        help="音频包输出根目录 (默认: docs/audio_mp3)",
    )
    parser.add_argument(
        "--only",
        default="",
        help="仅重新生成指定编号（英文逗号分隔，如: 101,203,305）",
    )
    parser.add_argument(
        "--export-doc",
        default=str(repo_root / "docs" / "MP3语音提示词库.md"),
        help="导出词库 Markdown 文档路径 (默认: docs/MP3语音提示词库.md)",
    )
    parser.add_argument(
        "--no-doc",
        action="store_true",
        help="跳过刷新 Markdown 文档",
    )
    return parser.parse_args()


def main() -> None:
    args = parse_args()
    try:
        asyncio.run(async_main(args))
    except KeyboardInterrupt:
        print("\n[中断] 用户取消执行。", file=sys.stderr)
        sys.exit(130)
    except Exception as exc:  # noqa: BLE001
        print(f"\n[致命错误] {exc}", file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()

