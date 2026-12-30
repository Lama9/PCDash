"""CC statusLine 包装器 — 落盘 statusLine 数据供 PCDash 服务端读取，并透传给 claude-hud 显示

用法（settings.json → statusLine.command）：
    python "D:\\ClaudeHook\\cc_statusline.py"

工作流程：
  1. 读取 Claude Code 写入 stdin 的 statusLine JSON（含 rate_limits / model / context_window）
  2. 原子写入 %LOCALAPPDATA%\\PCDash\\cc\\<session_id>.json（不做任何网络请求）
  3. 把同一份 stdin 交给 claude-hud（node）渲染，原样输出其 stdout

稳定性约定：任何异常都被吞掉，退出码恒为 0，stdout 至少输出一行兜底文本。
只用标准库；源码在仓库 pcdash-server\\，部署拷贝在 D:\\ClaudeHook\\，修改后需同步。
"""

import glob
import json
import os
import re
import shutil
import subprocess
import sys
import time

# claude-hud 子进程超时（秒）
HUD_TIMEOUT = 5
# 兜底 node 路径（PATH 中找不到 node 时使用）
NODE_FALLBACK = r"D:\Program Files\nodejs\node.exe"


def _spool_dir() -> str:
    """spool 目录：%LOCALAPPDATA%\\PCDash\\cc"""
    base = os.environ.get("LOCALAPPDATA") or os.path.expanduser("~")
    return os.path.join(base, "PCDash", "cc")


def write_spool(raw: bytes) -> None:
    """解析 stdin 并原子写入 spool 文件，失败静默"""
    try:
        data = json.loads(raw.decode("utf-8", errors="replace"))
        sid = str(data.get("session_id") or "")
        sid = re.sub(r"[^0-9A-Za-z_-]", "", sid)[:64]
        if not sid:
            return
        d = _spool_dir()
        os.makedirs(d, exist_ok=True)
        path = os.path.join(d, sid + ".json")
        tmp = path + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump({"ts": time.time(), "raw": data}, f, ensure_ascii=False)
        os.replace(tmp, path)  # 原子替换，服务端不会读到半截文件
    except Exception:
        pass


def _find_hud() -> list[str] | None:
    """定位 claude-hud 最新版本的 dist/index.js 及 node 可执行文件"""
    cfg = os.environ.get("CLAUDE_CONFIG_DIR") or os.path.join(os.path.expanduser("~"), ".claude")
    dirs = glob.glob(os.path.join(cfg, "plugins", "cache", "claude-hud", "claude-hud", "*", "dist", "index.js"))
    if not dirs:
        return None

    def _ver(p: str) -> tuple:
        v = os.path.basename(os.path.dirname(os.path.dirname(p)))
        return tuple(int(x) if x.isdigit() else 0 for x in v.split("."))

    script = max(dirs, key=_ver)
    node = shutil.which("node") or (NODE_FALLBACK if os.path.isfile(NODE_FALLBACK) else None)
    if not node:
        return None
    return [node, script]


def run_hud(raw: bytes) -> bytes:
    """运行 claude-hud 并返回其 stdout；失败返回空"""
    try:
        cmd = _find_hud()
        if not cmd:
            return b""
        r = subprocess.run(cmd, input=raw, stdout=subprocess.PIPE,
                           stderr=subprocess.DEVNULL, timeout=HUD_TIMEOUT)
        return r.stdout or b""
    except Exception:
        return b""


def main() -> int:
    try:
        raw = sys.stdin.buffer.read()
    except Exception:
        raw = b""

    write_spool(raw)          # 先落盘（毫秒级），再渲染 HUD
    out = run_hud(raw)

    try:
        if out.strip():
            sys.stdout.buffer.write(out)
        else:
            sys.stdout.write("PCDash\n")  # HUD 不可用时的兜底文本，保证状态栏非空
        sys.stdout.flush()
    except Exception:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
