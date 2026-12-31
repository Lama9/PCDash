# /// script
# requires-python = ">=3.10"
# ///
"""
网页资源打包：gzip 压缩后生成 C 头文件，内嵌到固件中（参考 DHTProject 的做法）。

用法（在本目录下）：
    uv run gen_web.py

输入：
    src/index.html                 单页应用（含内联 CSS/JS）
输出：
    PCDash/src/web/web_assets.h（目录为仓库内 Tools/web_gen）

若本机安装了 Node.js，会先对 index.html 中的脚本做语法检查。
"""
import gzip
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
OUT = HERE.parent.parent / "PCDash" / "src" / "web" / "web_assets.h"

ASSETS = [
    ("WEB_INDEX_HTML_GZ", HERE / "src" / "index.html"),
]


def check_js(html: str) -> None:
    """用 node --check 检查内联脚本语法"""
    node = shutil.which("node")
    if not node:
        print("  [跳过] 未找到 node，不做 JS 语法检查")
        return
    scripts = re.findall(r"<script>(.*?)</script>", html, re.S)
    for i, js in enumerate(scripts):
        with tempfile.NamedTemporaryFile("w", suffix=".js", delete=False, encoding="utf-8") as f:
            f.write(js)
            path = f.name
        r = subprocess.run([node, "--check", path], capture_output=True, text=True)
        Path(path).unlink(missing_ok=True)
        if r.returncode:
            print(r.stderr, file=sys.stderr)
            sys.exit(f"JS 语法错误（第 {i + 1} 段脚本）")
    print(f"  JS 语法检查通过（{len(scripts)} 段脚本）")


def main() -> None:
    OUT.parent.mkdir(parents=True, exist_ok=True)
    lines = [
        "// 自动生成文件，请勿手动修改。生成工具：tools/web_gen/gen_web.py",
        "// 内容为 gzip 压缩后的网页资源",
        "#pragma once",
        "#include <stdint.h>",
        "",
    ]
    total = 0
    for name, path in ASSETS:
        raw = path.read_bytes()
        if path.suffix == ".html":
            check_js(raw.decode("utf-8"))
        gz = gzip.compress(raw, compresslevel=9, mtime=0)
        total += len(gz)
        print(f"  {path.name}: {len(raw)} -> {len(gz)} 字节")
        lines.append(f"// {path.name}（原始 {len(raw)} 字节）")
        lines.append(f"static const uint8_t {name}[{len(gz)}] = {{")
        for i in range(0, len(gz), 24):
            lines.append("  " + ",".join(f"0x{b:02X}" for b in gz[i:i + 24]) + ",")
        lines.append("};")
        lines.append("")
    OUT.write_text("\n".join(lines), encoding="utf-8")
    print(f"合计 {total} 字节 -> {OUT}")


if __name__ == "__main__":
    main()
