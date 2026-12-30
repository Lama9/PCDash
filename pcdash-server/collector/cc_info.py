"""CC 会话详情采集 — 读取 statusLine 落盘文件与 transcript，提供会话名/模型/上下文/任务进度/额度

数据来源（全部为本机文件，不做任何网络请求，不读取任何凭证）：
  - spool 文件：cc_statusline.py 写入的 %LOCALAPPDATA%\\PCDash\\cc\\<session_id>.json
  - transcript：Claude Code 会话记录 jsonl，仅增量解析 TaskCreate/TaskUpdate/TodoWrite

线程模型：后台线程每 scan_interval 秒采集一次，结果加锁缓存；HTTP 请求只读缓存。
"""

import json
import logging
import os
import threading
import time
from pathlib import Path

logger = logging.getLogger(__name__)

_SPOOL_MAX_AGE = 8 * 3600       # spool 文件超过 8 小时未更新则删除
_TRANSCRIPT_IDLE = 8 * 3600     # transcript 超过 8 小时未登记则停止跟踪
NAME_MAX_BYTES = 47             # 会话名上限（ESP CCSession.name[48]）
ACT_MAX_BYTES = 31              # 当前动作上限（ESP CCSession.act[32]）
_UNSUPPORTED = "·"              # 字库外字符的替代符（本身在字符集内）
_CONFIG_DIR = Path(__file__).resolve().parent.parent / "config"


def safe_utf8(s, max_bytes: int) -> str:
    """按 UTF-8 字符边界截断，保证编码后不超过 max_bytes 字节"""
    if not isinstance(s, str):
        s = "" if s is None else str(s)
    s = " ".join(s.split())  # 去掉换行/多余空白
    b = s.encode("utf-8")
    if len(b) <= max_bytes:
        return s
    return b[:max_bytes].decode("utf-8", errors="ignore")


class _TranscriptState:
    """单个 transcript 的增量解析状态"""

    def __init__(self, path: str):
        self.path = path
        self.offset = 0
        self.size = 0
        self.tasks: dict[str, str] = {}   # task_id → status
        self.touched = time.time()        # 最近一次被登记的时间

    def progress(self) -> tuple[int, int]:
        """返回 (已完成数, 总数)"""
        total = len(self.tasks)
        done = sum(1 for st in self.tasks.values() if st == "completed")
        return done, total


class CCInfoCollector:
    def __init__(self, cfg: dict | None = None):
        cfg = cfg or {}
        spool = (cfg.get("spool_dir") or "").strip()
        if not spool:
            base = os.environ.get("LOCALAPPDATA") or os.path.expanduser("~")
            spool = os.path.join(base, "PCDash", "cc")
        self._spool_dir = spool
        self._ascii_only = bool(cfg.get("name_ascii_only", False))
        self._charset = self._load_charset(cfg.get("name_charset", ""))
        if self._charset is None and not self._ascii_only:
            self._ascii_only = True   # 没有字符集时只能保证 ASCII 可显示
        self._interval = max(1, int(cfg.get("scan_interval", 2)))
        self._max_read = max(65536, int(cfg.get("transcript_max_read", 2 * 1024 * 1024)))

        self._lock = threading.Lock()
        self._sessions: dict[str, dict] = {}      # session_id → {name, mdl, ctx, ts}
        self._quota: dict | None = None           # {h5, h5r, d7, d7r, ts}
        self._transcripts: dict[str, _TranscriptState] = {}   # session_id → 状态
        self._stop = threading.Event()

    @staticmethod
    def _load_charset(name: str) -> set | None:
        """读取 ESP 字库字符集清单（相对路径基于 config 目录）；失败返回 None"""
        name = (name or "").strip()
        if not name:
            return None
        path = Path(name) if Path(name).is_absolute() else _CONFIG_DIR / name
        try:
            chars = set(path.read_text(encoding="utf-8").rstrip("\r\n"))
            logger.info("CC 会话名字符集: %s（%d 字）", path, len(chars))
            return chars
        except OSError as e:
            logger.warning("CC 会话名字符集读取失败，退回 ASCII 模式: %s", e)
            return None

    def filter_text(self, s: str) -> str:
        """把文本限制在 ESP 能显示的字符内：字库外的字符（连续的合并为一个）替换为 '·'"""
        s = " ".join((s or "").split())
        ok = (lambda c: c in self._charset) if self._charset is not None else (lambda c: ord(c) < 128)
        out, prev_bad = [], False
        for c in s:
            if ok(c):
                out.append(c)
                prev_bad = False
            elif not prev_bad:
                out.append(_UNSUPPORTED if self._charset is not None else "")
                prev_bad = True
        return "".join(out).strip(" ·-_")

    def filter_act(self, s: str) -> str:
        """当前动作文本：按字库过滤并截断"""
        return safe_utf8(self.filter_text(s), ACT_MAX_BYTES)

    # ── 对外接口（线程安全）────────────────────────────────────
    def note_transcript(self, session_id: str, path: str) -> None:
        """Hook 上报时登记 transcript 路径（statusLine 未刷新的会话也能取到进度）"""
        if not session_id or not path:
            return
        with self._lock:
            st = self._transcripts.get(session_id)
            if st is None or st.path != path:
                self._transcripts[session_id] = _TranscriptState(path)
            else:
                st.touched = time.time()

    def forget(self, session_id: str) -> None:
        """会话结束时清理缓存与 spool 文件"""
        with self._lock:
            self._sessions.pop(session_id, None)
            self._transcripts.pop(session_id, None)
        try:
            os.remove(os.path.join(self._spool_dir, session_id + ".json"))
        except OSError:
            pass

    def get_session(self, session_id: str) -> dict:
        """返回会话详情 {name, mdl, ctx, td, tt}，缺失字段不出现"""
        with self._lock:
            out = dict(self._sessions.get(session_id, {}))
            st = self._transcripts.get(session_id)
            if st:
                out["td"], out["tt"] = st.progress()
        out.pop("ts", None)
        return out

    def get_quota(self) -> dict | None:
        """返回额度 {h5, h5s, d7, d7s, age}；无数据返回 None"""
        with self._lock:
            q = dict(self._quota) if self._quota else None
        if not q:
            return None
        now = time.time()
        out = {"age": int(max(0, now - q["ts"]))}
        for key in ("h5", "d7"):
            used, reset = q.get(key), q.get(key + "r")
            if used is None:
                continue
            left = int(reset - now) if reset else 0
            if reset and left <= 0:
                used, left = 0, 0   # 窗口已重置，不显示旧值
            out[key] = int(round(used))
            out[key + "s"] = max(0, left)
        return out if ("h5" in out or "d7" in out) else None

    # ── 后台线程 ────────────────────────────────────────────
    def start(self) -> threading.Thread:
        t = threading.Thread(target=self._loop, daemon=True, name="cc-collector")
        t.start()
        logger.info("CC 详情采集启动 (spool=%s, 间隔 %ds)", self._spool_dir, self._interval)
        return t

    def stop(self) -> None:
        self._stop.set()

    def _loop(self) -> None:
        while not self._stop.is_set():
            try:
                self._scan_spool()
                self._scan_transcripts()
            except Exception as e:
                logger.error("CC 详情采集异常: %s", e, exc_info=True)
            self._stop.wait(self._interval)

    # ── spool 扫描 ──────────────────────────────────────────
    def _scan_spool(self) -> None:
        if not os.path.isdir(self._spool_dir):
            return
        now = time.time()
        sessions: dict[str, dict] = {}
        best_q: dict | None = None
        transcripts: dict[str, str] = {}

        for entry in os.scandir(self._spool_dir):
            if not entry.name.endswith(".json"):
                continue
            try:
                if now - entry.stat().st_mtime > _SPOOL_MAX_AGE:
                    os.remove(entry.path)
                    continue
                with open(entry.path, "r", encoding="utf-8") as f:
                    doc = json.load(f)
            except (OSError, ValueError):
                continue   # 文件被占用/写入中/损坏 → 本轮跳过

            raw = doc.get("raw") or {}
            ts = float(doc.get("ts") or 0)
            sid = raw.get("session_id")
            if not sid:
                continue

            sessions[sid] = {
                "name": self._pick_name(raw),
                "mdl":  safe_utf8((raw.get("model") or {}).get("display_name", ""), 11),
                "ctx":  self._ctx(raw),
                "ts":   ts,
            }
            if raw.get("transcript_path"):
                transcripts[sid] = raw["transcript_path"]

            rl = raw.get("rate_limits") or {}
            fh, sd = rl.get("five_hour") or {}, rl.get("seven_day") or {}
            if fh.get("used_percentage") is not None or sd.get("used_percentage") is not None:
                if best_q is None or ts > best_q["ts"]:
                    best_q = {
                        "h5": fh.get("used_percentage"), "h5r": fh.get("resets_at"),
                        "d7": sd.get("used_percentage"), "d7r": sd.get("resets_at"),
                        "ts": ts,
                    }

        with self._lock:
            self._sessions = sessions
            if best_q:
                self._quota = best_q
        for sid, path in transcripts.items():
            self.note_transcript(sid, path)

    def _pick_name(self, raw: dict) -> str:
        """会话名：session_name → 项目目录名 → CC-<ID>，均按 ESP 字库字符集过滤
        过滤后有效字符少于 2 个视为不可用，取下一候选"""
        ws = raw.get("workspace") or {}
        proj = ws.get("project_dir") or raw.get("cwd") or ""
        for cand in (raw.get("session_name") or "", Path(proj).name if proj else ""):
            name = self.filter_text(cand)
            if len(name.replace(_UNSUPPORTED, "").replace(" ", "")) >= 2:
                return safe_utf8(name, NAME_MAX_BYTES)
        return "CC-" + str(raw.get("session_id", ""))[:4]

    @staticmethod
    def _ctx(raw: dict) -> int:
        try:
            v = (raw.get("context_window") or {}).get("used_percentage")
            return int(round(float(v))) if v is not None else -1
        except (TypeError, ValueError):
            return -1

    # ── transcript 增量解析 ──────────────────────────────────
    def _scan_transcripts(self) -> None:
        now = time.time()
        with self._lock:
            # 清理长期未登记的跟踪项
            for sid in [s for s, st in self._transcripts.items() if now - st.touched > _TRANSCRIPT_IDLE]:
                self._transcripts.pop(sid, None)
            items = list(self._transcripts.values())
        for st in items:
            try:
                self._read_incremental(st)
            except OSError:
                pass   # 文件不存在/被占用 → 下轮重试

    def _read_incremental(self, st: _TranscriptState) -> None:
        size = os.path.getsize(st.path)
        if size < st.offset:          # 文件被截断/重写 → 从头开始
            st.offset, st.tasks = 0, {}
        if size == st.offset:
            return
        with open(st.path, "rb") as f:
            f.seek(st.offset)
            chunk = f.read(self._max_read)
        end = chunk.rfind(b"\n")
        if end < 0:
            if len(chunk) >= self._max_read:   # 超长单行，跳过避免卡死
                st.offset += len(chunk)
            return
        st.offset += end + 1                    # 不完整的最后一行留待下轮
        for line in chunk[:end].split(b"\n"):
            # 先做字节级过滤，只对相关行做 JSON 解析
            if b"Task" not in line and b"TodoWrite" not in line:
                continue
            try:
                rec = json.loads(line)
            except ValueError:
                continue
            self._apply_record(st, rec)

    @staticmethod
    def _apply_record(st: _TranscriptState, rec: dict) -> None:
        # TaskCreate 的结果：user 记录 toolUseResult.task.id
        tur = rec.get("toolUseResult")
        if isinstance(tur, dict):
            task = tur.get("task")
            if isinstance(task, dict) and task.get("id") is not None and "subject" in task:
                st.tasks.setdefault(str(task["id"]), "pending")

        msg = rec.get("message")
        if rec.get("type") != "assistant" or not isinstance(msg, dict):
            return
        for c in msg.get("content") or []:
            if not isinstance(c, dict) or c.get("type") != "tool_use":
                continue
            name, inp = c.get("name"), c.get("input") or {}
            if name == "TaskUpdate" and inp.get("taskId") is not None:
                tid, status = str(inp["taskId"]), inp.get("status")
                if status == "deleted":
                    st.tasks.pop(tid, None)
                elif status:
                    st.tasks[tid] = status
            elif name == "TodoWrite" and isinstance(inp.get("todos"), list):
                # 旧版 TodoWrite：整表替换
                st.tasks = {str(i): (t.get("status") or "pending")
                            for i, t in enumerate(inp["todos"]) if isinstance(t, dict)}
