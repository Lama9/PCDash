"""HTTP 服务 — Flask 提供 /api/status 和 /api/background 接口供 ESP 轮询"""

import time
import threading
import logging
import psutil
from flask import Flask, jsonify, Response, request
from version import __version__

logger = logging.getLogger(__name__)

_app = Flask(__name__)
_latest_data: dict = {}
_bg_image_bytes: bytes = b""
_bg_hash: str = ""
_lock = threading.Lock()

# CC 状态相关
_cc_sessions: dict = {}          # key: session_id → {state, event, label, cwd, updated_at}
_CC_SESSION_TTL = 28800          # 8 小时僵尸兜底（CC 崩溃未发 Stop 时）；正常状态由 Hook 事件驱动，不依赖超时
_CC_ALARM_TTL   = 720            # alarm/error 12 分钟自动过期（2× 心跳间隔；CC 存活时心跳持续刷新）
_CC_PRIORITY = ["alarm", "error", "busy", "thinking", "success", "idle", "off", "unknown"]
_CC_MAX_SESSIONS = 6             # 与 ESP 端 MAX_CC_SESSIONS 一致

# CC 详情采集器（collector.cc_info.CCInfoCollector），由 main.py 注入；为 None 时只输出 v1 字段
_cc_info = None
_cc_show_action = True


def set_cc_info(collector, show_action: bool = True) -> None:
    """注入 CC 详情采集器"""
    global _cc_info, _cc_show_action
    _cc_info = collector
    _cc_show_action = show_action


def _cc_active_sorted(now: float) -> list:
    """返回未过期的 CC 会话，按 优先级 → 最近更新 排序（调用方需持有 _lock）"""
    active = [(sid, s) for sid, s in _cc_sessions.items()
              if now - s["updated_at"] < (
                  _CC_ALARM_TTL if s["state"] in ("alarm", "error") else _CC_SESSION_TTL
              )]

    def _key(item):
        st = item[1]["state"]
        pri = _CC_PRIORITY.index(st) if st in _CC_PRIORITY else len(_CC_PRIORITY)
        return (pri, -item[1]["updated_at"])

    return sorted(active, key=_key)


def _cc_build(now: float) -> dict:
    """组装下发给 ESP 的 cc 对象（v2，向后兼容 v1 字段）"""
    from collector.cc_info import safe_utf8, NAME_MAX_BYTES
    with _lock:
        sorted_sessions = [(sid, dict(s)) for sid, s in _cc_active_sorted(now)]

    sessions = []
    for sid, s in sorted_sessions[:_CC_MAX_SESSIONS]:
        item = {"id": sid[:8], "state": s["state"]}
        if _cc_info is not None:
            det = _cc_info.get_session(sid)
            item["name"] = det.get("name") or safe_utf8(_cc_info.filter_text(s.get("label") or "") or "CC",
                                                        NAME_MAX_BYTES)
            item["act"]  = _cc_info.filter_act(s.get("act", "")) if _cc_show_action else ""
            item["mdl"]  = det.get("mdl", "")
            item["ctx"]  = det.get("ctx", -1)
            item["td"]   = det.get("td", 0)
            item["tt"]   = det.get("tt", 0)
            item["age"]  = int(max(0, now - s["updated_at"]))
        sessions.append(item)

    cc = {
        "v":        2,
        "state":    sorted_sessions[0][1]["state"] if sorted_sessions else "off",
        "count":    len(sorted_sessions),
        "sessions": sessions,
    }
    if _cc_info is not None:
        q = _cc_info.get_quota()
        if q:
            cc["q"] = q
    return cc

# 禁用 Flask 默认的请求日志（太吵）
log = logging.getLogger("werkzeug")
log.setLevel(logging.WARNING)


def update_data(data: dict) -> None:
    """更新最新数据（线程安全）"""
    global _latest_data
    with _lock:
        _latest_data = data


def set_background(image_bytes: bytes, img_hash: str) -> None:
    """设置背景图数据（线程安全）"""
    global _bg_image_bytes, _bg_hash
    with _lock:
        _bg_image_bytes = image_bytes
        _bg_hash = img_hash
    logger.info("背景图已更新 hash=%s size=%d bytes", img_hash, len(image_bytes))


def get_bg_hash() -> str:
    """返回当前背景图哈希（无背景时返回空串）"""
    return _bg_hash


@_app.route("/api/status")
def api_status():
    # session 持久有效，直到 Hook 主动上报新状态（含 "off"）或 8 小时僵尸兜底
    # alarm/error 额外限制 12 分钟，防止权限弹窗未响应时永久卡红灯
    with _lock:
        data = dict(_latest_data)
    if not data:
        # 启动后首轮采集未完成（天气定位等可能耗时数秒）：返回 503，ESP 按失败处理，避免登记出无 id 的设备
        return jsonify({"status": "starting", "srv_ver": __version__}), 503
    data["cc"] = _cc_build(time.time())
    return jsonify(data)


@_app.route("/api/background")
def api_background():
    """返回当前背景图（JPEG 二进制），无背景时返回 404"""
    with _lock:
        data = _bg_image_bytes
    if not data:
        return "", 404
    return Response(data, mimetype="image/jpeg")


@_app.route("/api/ping")
def api_ping():
    return jsonify({"status": "ok", "ver": __version__})


@_app.route("/api/cc-status", methods=["POST"])
def api_cc_status_post():
    data = request.get_json(silent=True) or {}
    session_id = data.get("session_id") or "unknown"
    state      = data.get("state", "unknown")
    event      = data.get("event", "")
    label      = data.get("label", "")
    cwd        = data.get("cwd", "")
    pid        = data.get("pid")
    transcript = data.get("transcript_path") or ""
    tool       = data.get("tool") or ""
    target     = data.get("target") or ""

    with _lock:
        if state == "off":
            # CC 会话正常结束，主动删除 session；不再等超时
            _cc_sessions.pop(session_id, None)
        elif state == "heartbeat":
            # 心跳：只刷新 updated_at，不改变已有状态；session 不存在则忽略
            if session_id in _cc_sessions:
                _cc_sessions[session_id]["updated_at"] = time.time()
        else:
            prev = _cc_sessions.get(session_id, {})
            # 当前动作：PreToolUse 时更新；新一轮提问时清空；其余事件保留上一个动作
            act = prev.get("act", "")
            if tool:
                act = f"{tool} {target}".strip()
            elif event in ("UserPromptSubmit", "SessionStart"):
                act = ""
            _cc_sessions[session_id] = {
                "state":      state,
                "event":      event,
                "label":      label,
                "cwd":        cwd,
                "pid":        pid,
                "act":        act,
                "updated_at": time.time(),
            }

    # 锁外通知详情采集器（采集器有自己的锁）
    if _cc_info is not None:
        if state == "off":
            _cc_info.forget(session_id)
        elif transcript:
            _cc_info.note_transcript(session_id, transcript)

    logger.info("[CC] session=%-24s  state=%-10s  event=%-20s  label=%s",
                session_id[:24], state, event, label or cwd)
    return jsonify({"ok": True})


@_app.route("/api/cc-status", methods=["GET"])
def api_cc_status_get():
    now = time.time()
    with _lock:
        sorted_sessions = [(sid, dict(s)) for sid, s in _cc_active_sorted(now)]

    sessions_out = []
    for sid, s in sorted_sessions:
        item = {
            "session_id": sid,
            "state":      s["state"],
            "label":      s["label"] or s["cwd"],
            "act":        s.get("act", ""),
            "age_ms":     int((now - s["updated_at"]) * 1000),
        }
        if _cc_info is not None:
            item.update(_cc_info.get_session(sid))
        sessions_out.append(item)

    out = {
        "state":    sorted_sessions[0][1]["state"] if sorted_sessions else "unknown",
        "count":    len(sessions_out),
        "sessions": sessions_out,
    }
    if _cc_info is not None:
        out["quota"] = _cc_info.get_quota()
        out["esp"] = _cc_build(now)   # 调试用：ESP 实际收到的 cc 对象
    return jsonify(out)


_CC_HEARTBEAT_INTERVAL = 300     # 5 分钟检测一次


def _heartbeat_loop() -> None:
    """后台线程：每 5 分钟按 session 各自的 pid 判断是否还存活，只续期真正活着的 alarm/error session"""
    while True:
        time.sleep(_CC_HEARTBEAT_INTERVAL)
        now = time.time()
        with _lock:
            for sid, s in _cc_sessions.items():
                if s["state"] not in ("alarm", "error"):
                    continue
                pid = s.get("pid")
                if pid and psutil.pid_exists(pid):
                    s["updated_at"] = now
                    logger.debug("[CC] 心跳续期 session=%.8s state=%s pid=%s", sid, s["state"], pid)


def start_server(host: str = "0.0.0.0", port: int = 8266) -> threading.Thread:
    """在后台线程启动 Flask 服务"""
    def _run():
        logger.info("HTTP 服务启动: http://%s:%d/api/status", host, port)
        _app.run(host=host, port=port, threaded=True, use_reloader=False)

    t = threading.Thread(target=_run, daemon=True, name="http-server")
    t.start()
    hb = threading.Thread(target=_heartbeat_loop, daemon=True, name="cc-heartbeat")
    hb.start()
    return t
