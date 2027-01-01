"""PCDash Monitor Service 版本号

发布新功能或修复时递增（语义化版本 MAJOR.MINOR.PATCH），与同期固件 APP_VERSION 对齐。
启动日志、/api/ping、/api/status（srv_ver 字段）和 Windows 托盘菜单都会显示它，用于确认各 PC 是否已更新。

变更记录：
  1.6.0 (2027-01-01) mDNS 广播 _pcdash._tcp 供 ESP 自动发现；增加版本号管理
"""

__version__ = "1.6.0"
