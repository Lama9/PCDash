"""生成 CC 会话名中文字库的字符集清单（服务端过滤与字库生成共用的唯一来源）

字符集 = ASCII 可见字符 + GB2312 一级汉字（3755）+ 常用中文标点 + 本机会话名中实际出现的字符
用法：python -I build_charset.py   （只用标准库）
输出：pcdash-server/config/cjk14_charset.txt（UTF-8，单行，已排序去重）
"""
import json
import os
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / "pcdash-server" / "config" / "cjk14_charset.txt"

# 常用中文标点与符号
PUNCT = "，。、：；！？“”‘’（）《》【】—…·～￥％＋－×÷＝"


def gb2312_level1() -> str:
    """GB2312 一级汉字：区 16~55（0xB0~0xD7），位 1~94；55 区只到 89 位"""
    chars = []
    for hi in range(0xB0, 0xD8):
        for lo in range(0xA1, 0xFF):
            if hi == 0xD7 and lo > 0xF9:
                break
            try:
                chars.append(bytes([hi, lo]).decode("gb2312"))
            except UnicodeDecodeError:
                pass
    return "".join(chars)


def local_session_names() -> str:
    """从本机 transcript 收集 ai-title / agent-name，补充字符集外的常用字"""
    base = Path(os.environ.get("CLAUDE_CONFIG_DIR") or Path.home() / ".claude") / "projects"
    text = []
    for f in base.glob("*/*.jsonl"):
        try:
            with open(f, "r", encoding="utf-8", errors="ignore") as fp:
                for line in fp:
                    if '"ai-title"' not in line and '"agent-name"' not in line:
                        continue
                    try:
                        rec = json.loads(line)
                    except ValueError:
                        continue
                    text.append(rec.get("aiTitle") or rec.get("agentName") or "")
        except OSError:
            pass
    return "".join(text)


def main() -> None:
    ascii_chars = "".join(chr(c) for c in range(0x20, 0x7F))
    level1 = gb2312_level1()
    base = set(ascii_chars + level1 + PUNCT)
    extra = {c for c in local_session_names() if ord(c) >= 0x80 and c not in base and c.isprintable()}
    # 只补 CJK 统一表意文字与全角符号，忽略 emoji 等
    extra = {c for c in extra if 0x3000 <= ord(c) <= 0x9FFF or 0xFF00 <= ord(c) <= 0xFFEF}
    charset = "".join(sorted(base | extra))
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(charset, encoding="utf-8")
    print(f"ASCII={len(ascii_chars)} GB2312一级={len(level1)} 标点={len(PUNCT)} 会话名补充={len(extra)} {''.join(sorted(extra))}")
    print(f"共 {len(charset)} 字 -> {OUT}")


if __name__ == "__main__":
    main()
