"""mDNS 广播 — 以 _pcdash._tcp 服务通告本机 PCDash HTTP 服务，供 ESP 端自动发现

ESP 端在设置中开启"自动发现"后，每 2 分钟查询一次 _pcdash._tcp：
新 PC 自动加入空槽位；TXT 中的 id（设备名）用于识别 DHCP 换 IP 后的同一台 PC。
依赖 zeroconf（纯 Python）；未安装时只打印警告，不影响其它功能。
"""

import re
import socket
import logging
import threading

import psutil

logger = logging.getLogger(__name__)

SERVICE_TYPE = "_pcdash._tcp.local."
_CHECK_INTERVAL = 60            # 每 60 秒检查一次本机 IP 是否变化

_stop = threading.Event()
_zc = None
_info = None


def _local_ipv4() -> list[str]:
    """本机所有有效 IPv4（排除回环、APIPA 和未启用的网卡）"""
    stats = psutil.net_if_stats()
    ips = []
    for name, addrs in psutil.net_if_addrs().items():
        if name in stats and not stats[name].isup:
            continue
        for a in addrs:
            if a.family == socket.AF_INET and not a.address.startswith(("127.", "169.254.")):
                ips.append(a.address)
    return sorted(set(ips))


def _safe_label(s: str, fallback: str) -> str:
    """mDNS 主机名只用 ASCII 字母数字和连字符"""
    s = re.sub(r"[^A-Za-z0-9-]", "-", s).strip("-")[:63]
    return s or fallback


def _build_info(device_name: str, port: int, ips: list[str], full_name: str | None = None):
    from zeroconf import ServiceInfo
    instance = re.sub(r"[.\x00-\x1f]", "-", device_name)[:63] or "PCDash"
    host = _safe_label(socket.gethostname(), "pcdash-pc")
    return ServiceInfo(
        SERVICE_TYPE,
        full_name or f"{instance}.{SERVICE_TYPE}",
        port=port,
        properties={"id": device_name, "ver": "1"},
        server=f"{host}-pcdash.local.",     # 加后缀，避免与系统自带的 mDNS 主机名应答冲突
        parsed_addresses=ips,
    )


def _close() -> None:
    """注销并关闭当前 zeroconf 实例"""
    global _zc, _info
    if _zc is not None:
        try:
            if _info is not None:
                _zc.unregister_service(_info)
            _zc.close()
        except Exception:
            pass
    _zc, _info = None, None


def _run(device_name: str, port: int) -> None:
    global _zc, _info
    try:
        from zeroconf import Zeroconf, IPVersion
    except ImportError:
        logger.warning("未安装 zeroconf，跳过 mDNS 广播（pip install zeroconf）")
        return

    # zeroconf 在创建时按当时的网卡绑定 socket：开机时服务可能早于网卡拿到 IP（systemd network.target），
    # 此时创建会绑定落空、局域网收不到应答。因此没有 IP 就先等；IP 变化时整体重建实例，而不是 update_service。
    ips: list[str] = []
    name = None                      # 首次注册后的实例名（可能因重名被自动改过），重建时沿用
    while not _stop.is_set():
        new_ips = _local_ipv4()
        if new_ips != ips or (_zc is None and new_ips):
            _close()
            ips = new_ips
            if ips:
                try:
                    _zc = Zeroconf(ip_version=IPVersion.V4Only)
                    _info = _build_info(device_name, port, ips, name)
                    _zc.register_service(_info, allow_name_change=True)
                    name = _info.name
                    logger.info("mDNS 广播已启动: %s  端口 %d  地址 %s", _info.name, port, ", ".join(ips))
                except Exception as e:
                    logger.warning("mDNS 广播启动失败: %s", e)
                    _close()
            else:
                logger.info("mDNS 等待网络（本机暂无 IPv4 地址）")
        # 未广播时 5 秒检查一次，广播中 60 秒检查一次 IP 变化
        _stop.wait(_CHECK_INTERVAL if _zc is not None else 5)

def start(device_name: str, port: int) -> None:
    """后台线程启动广播（注册过程会做名称冲突探测，耗时约 1~2 秒）"""
    threading.Thread(target=_run, args=(device_name, port), daemon=True, name="mdns-announce").start()


def stop() -> None:
    """注销服务（退出时调用，让 ESP 端尽快得知下线）"""
    _stop.set()
    _close()

