# CC 会话详情与额度显示 — 实现方案

## 变更记录

| 日期 | 版本 | 修改内容 | 模型 |
|---|---|---|---|
| 2026-12-31 | v0.4 | P3 完成：点击 CC 页列表行把该会话钉为焦点（按 session id 记忆，卡片显示 `PIN`），点卡片或被钉会话结束后恢复自动；列表 `#N` 保持服务端序号；新增串口指令 `CC:FOCUS:n` | Claude Opus 5.5 (claude-opus-5-5) |
| 2026-12-31 | v0.3 | P3 部分实施：主屏 CC 按钮显示 5H 已用量 `[CC-N] 5H xx%`；CC 页 CTX 条按 claude-hud getContextColor 变色（<70 绿 / 70~84 黄 / ≥85 红）；主屏开机占位值统一改为 `--`，并修复星期标签从未更新的问题。点选列表切换焦点会话仍未做 | Claude Opus 5.5 (claude-opus-5-5) |
| 2026-12-30 | v0.2 | P1、P2 已实施：服务端 cc v2、CC 详情页、5H/7D 已用量（claude-hud 配色）、高对比度配色、截图工具；P2 中文字库 font_cjk14（GB2312 一级 + ASCII + 标点，14px 2bpp 微软雅黑，约 232KB Flash），服务端按 `config/cjk14_charset.txt` 过滤会话名，会话名上限 47 字节 | Claude Opus 5.5 (claude-opus-5-5) |
| 2026-12-30 | v0.1 | 初稿：整理实现方案，并写入用户已确认的决策（横条额度、ASCII 会话名兜底、不做串口 CC 详情、脚本部署到 D:\ClaudeHook） | Claude Opus 5.5 (claude-opus-5-5) |

> 状态：**P1、P2、P3 全部完成**。

---

## 一、目标

在 PCDash 的 ESP32 屏幕（ILI9341 320×240，LVGL v9）上显示以下内容：

- 当前 Claude Code 会话的 **名称、状态、当前动作、Todo 进度、上下文占用、模型名**
- 账户 **5 小时 / 7 天额度的剩余百分比和重置倒计时**
- 多会话并存时，显示一个焦点会话和其余会话的列表

**约束**：不能破坏现有功能（LED/音频声光、主屏、多 PC 切换、串口模式、ownerPC 机制），系统要保持稳定。

---

## 二、已确认的决策

| # | 议题 | 决策 |
|---|---|---|
| 1 | 额度区样式 | **横条**（`lv_bar`），不用圆环 |
| 2 | 会话名中文显示 | P1 先用 ASCII（项目目录名）兜底，P2 再接入 GB2312 中文字库 |
| 3 | 串口模式 | **不做** CC 详情的串口通道，CC 详情只走 WiFi/HTTP |
| 4 | 脚本部署位置 | 继续用 `D:\ClaudeHook` 的拷贝。`settings.json` 里的 hooks/statusLine 指向 `D:\ClaudeHook\*.py`。仓库 `pcdash-server\` 里的是源码，**每次修改后必须同步覆盖 `D:\ClaudeHook` 的拷贝** |

```mermaid
flowchart LR
    SRC["仓库源码<br/>pcdash-server\cc_hook.py<br/>pcdash-server\cc_statusline.py"] -->|每次修改后手动同步 Copy-Item| DEP["部署拷贝<br/>D:\ClaudeHook\cc_hook.py<br/>D:\ClaudeHook\cc_statusline.py"]
    DEP -->|settings.json 引用| CC[Claude Code]
```

同步命令（PowerShell）：

```powershell
Copy-Item X:\esp\PCDash\pcdash-server\cc_hook.py, X:\esp\PCDash\pcdash-server\cc_statusline.py D:\ClaudeHook\ -Force
```

---

## 三、现状盘点

| 环节 | 现有实现 | 关键约束 |
|---|---|---|
| Hook 上报 | `D:\ClaudeHook\cc_hook.py` → POST `127.0.0.1:18266/api/cc-status` | 只上报 `state/label/cwd/pid`，没有 `transcript_path` 和工具名 |
| 状态栏 | `settings.json` 的 `statusLine` → `claude-hud`（node） | 5h/7d 额度**只在 statusLine 的 stdin 里**（`rate_limits.five_hour/seven_day.used_percentage/resets_at`），hook 拿不到 |
| 服务端 | `transport\http_server.py`：`/api/status` 注入 `cc:{state,count,sessions[{id,state}]}` | 只有 HTTP 通道带 cc |
| ESP 解析 | `serial_recv.ino` 的 `serial_parseJSON()` 解析 `doc["cc"]`，有 ownerPC 机制 | WiFi 走 `http.getString()`，不受 `JSON_BUF_SIZE=1024` 限制 |
| ESP UI | 主屏 `ui_ButCCStatus`（`[CC-N]`）点击后进入 `cc_screen.cpp`（纯 LVGL，按需创建，返回时自动销毁） | `LV_MEM_SIZE=36KB`；每 200ms 持锁调一次 `cc_screen_update()` |
| 字体 | `ui_font_yahei14` 只含 ASCII 和约 200 个指定汉字 | 任意中文会话名会显示为空白 |
| 声光 | `cc_led.ino` 根据 `ccStatus.state` 跳变驱动 LED 和音频 | 不能受影响 |

---

## 四、总体架构

```mermaid
flowchart LR
    subgraph CC[Claude Code 进程]
        H[Hooks 事件]
        SL[statusLine 刷新]
    end
    H -->|stdin| HK["D:\ClaudeHook\cc_hook.py<br/>+transcript_path +tool"]
    SL -->|stdin JSON| W["D:\ClaudeHook\cc_statusline.py<br/>新增·包装器"]
    W -->|透传 stdin| HUD[claude-hud<br/>原样输出]
    HUD -->|stdout| SL
    W -->|原子写文件| SP[("%LOCALAPPDATA%\PCDash\cc\<br/>session_id.json")]
    HK -->|POST /api/cc-status| SRV
    subgraph SRV[pcdash-server]
        CI[collector/cc_info.py<br/>新增·后台线程 2s]
        HS[http_server.py<br/>会话表]
    end
    SP --> CI
    CI -->|增量读| TR[(transcript.jsonl)]
    CI --> HS
    HS -->|/api/status cc v2| ESP[ESP32 WiFi 轮询]
    ESP --> M[ccStatus 扩展]
    M --> UI[cc_screen 新布局]
    M --> LED[cc_led 不变]
```

**设计原则：**

1. **CC 侧零阻塞**：statusLine 包装器只写本地文件，不发网络请求。服务端或 ESP 出问题都不影响 CC 和 HUD。
2. **重活放服务端**：transcript 解析、会话名推断、额度过期判断都在服务端后台线程完成，Flask 请求只读缓存。
3. **协议向后兼容**：`cc` 对象只**新增**字段。旧固件忽略新字段，新固件遇到缺失字段显示 `--`。

---

## 五、字段协议

### 5.1 statusLine → 本地 spool 文件（服务端内部用）

路径：`%LOCALAPPDATA%\PCDash\cc\<session_id>.json`，写法是 tmp 文件加 `os.replace`，原子替换。

```json
{ "ts": 1767100000.12, "raw": { "...": "statusLine stdin 原文" } }
```

statusLine stdin 里会用到的字段（已在 claude-hud 源码 `dist\types.d.ts` 中确认）：

| 字段 | 用途 |
|---|---|
| `transcript_path` | 定位会话记录 |
| `cwd` | 项目目录名，作为会话名兜底 |
| `model.display_name` | 模型名 |
| `context_window.used_percentage` | 上下文占用 % |
| `rate_limits.five_hour.used_percentage / resets_at` | 5h 额度 |
| `rate_limits.seven_day.used_percentage / resets_at` | 7d 额度 |

> 只有订阅用户才有 `rate_limits`，而且一个会话要等模型首次回复后才有值。

### 5.2 Hook → 服务端（扩展现有 POST `/api/cc-status`）

```jsonc
{
  "session_id": "...", "state": "busy", "event": "PreToolUse",
  "cwd": "X:\\esp\\PCDash", "label": "PCDash", "pid": 1234,
  // ↓ 新增字段，旧服务端会忽略
  "transcript_path": "C:\\Users\\...\\xxx.jsonl",
  "tool": "Edit",                    // PreToolUse 的 tool_name
  "target": "app_binddata.cpp"       // tool_input 摘要：文件名 / 命令前 40 字符 / pattern
}
```

### 5.3 服务端 → ESP（`/api/status` 中的 `cc`，v2）

```jsonc
"cc": {
  "v": 2,                                  // 新增：协议版本
  "state": "busy", "count": 2,             // 不变
  "sessions": [                            // 按 优先级 → 最近活跃 排序，最多 6 条；第 1 条是焦点会话
    {
      "id": "a1b2c3d4", "state": "busy",   // 不变
      "name": "PCDash",                    // 会话名（UTF-8，≤30 字节；P1 为 ASCII）
      "act":  "Edit app_binddata.cpp",     // 当前动作（≤30 字节）
      "mdl":  "Opus 5.5",                  // 模型名（≤11 字节）
      "ctx":  42,                          // 上下文占用 %，-1 表示未知
      "td":   3, "tt": 7,                  // Todo 已完成 / 总数，tt=0 表示没有 todo
      "age":  12                           // 距最近一次事件的秒数
    }
  ],
  "q": {                                   // 账户级额度（所有会话共享）
    "h5": 35,  "h5s": 7980,                // 5h 已用 %，距重置的秒数
    "d7": 12,  "d7s": 273600,              // 7d 已用 %，距重置的秒数
    "age": 40                              // 额度数据是多少秒前的
  }
}
```

**约定：**

| 约定 | 原因 |
|---|---|
| 传已用 %，ESP 计算剩余 `100 - h5` | 与官方字段语义一致 |
| 重置时间传相对秒数，ESP 从收到时刻起本地倒数 | 不依赖 ESP 的 NTP |
| `now > resets_at` 时服务端置 `h5=0, h5s=0` | 窗口已重置，不显示旧值 |
| 没有 `rate_limits` 时不发 `q` | ESP 显示 `--`，不显示假数据 |
| 服务端按 UTF-8 字符边界截断 | 防止 ESP 端 `strlcpy` 截断半个字符导致乱码 |
| `sessions` 最多 6 条（等于 `MAX_CC_SESSIONS`） | 整个 cc 约 1KB 以内 |

### 5.4 串口通道

**不做**（决策 3）。`main.py` 的串口 payload 保持不变，串口模式下 CC 详情页只显示已有字段，其余为 `--`。

---

## 六、PC 端脚本设计

### 6.1 新增 `cc_statusline.py`（statusLine 包装器，只用标准库）

- 源码：`pcdash-server\cc_statusline.py`
- 部署：`D:\ClaudeHook\cc_statusline.py`

```mermaid
sequenceDiagram
    participant C as Claude Code
    participant W as cc_statusline.py
    participant F as spool 文件
    participant H as claude-hud(node)
    C->>W: stdin JSON
    W->>F: 原子写 session_id.json（try/except 吞掉所有异常）
    W->>H: subprocess，透传 stdin，timeout=2s
    H-->>W: stdout 文本
    W-->>C: 原样打印（hud 失败时打印兜底文本）
```

要点：

- 先写文件再调 HUD。任何异常都不能导致非 0 退出或 stdout 为空。
- HUD 命令通过 `--hud "<原 statusLine 命令>"` 传入，没有这个参数时脚本也能单独运行。
- `settings.json` 改为：`python "D:\ClaudeHook\cc_statusline.py" --hud "<原 claude-hud 命令>"`（改之前先备份）。
- 开销：Python 冷启动约 50–80ms，加上 node HUD，可以接受。

### 6.2 修改 `cc_hook.py`

- POST 体新增 `transcript_path`、`tool`、`target` 字段。
- 改完后同步到 `D:\ClaudeHook\cc_hook.py`。

### 6.3 新增 `collector\cc_info.py`

后台线程 `cc-collector`，每 2 秒运行一次：

```mermaid
flowchart TD
    A[扫描 spool 目录] --> B[按 session 更新 model/ctx/transcript_path]
    A --> C[取 ts 最新的 rate_limits → 全局 quota]
    D[会话表里的每个 session] --> E{transcript 有新内容?}
    E -->|是| F[从上次 offset seek<br/>每轮最多读 2MB<br/>最后一行不完整就留到下次]
    F --> G[提取: 会话名候选 / 最新 Todo 列表]
    E -->|否| H[跳过]
    G --> I[加锁写入缓存]
    C --> I
    B --> I
    J[清理: spool 超过 8h 或 SessionEnd 的文件] --> I
```

**会话名的取值优先级**（P0 用真实样本确认字段）：

1. 用户 `/rename` 设置的自定义标题
2. transcript 里的会话摘要
3. 第一条用户消息（截断到约 20 字）
4. `cwd` 目录名（兜底）

> P1 开启 `name_ascii_only=true`：上面的结果只要含非 ASCII 字符，就退回用第 4 项。

**Todo 进度**：取最后一次 `TodoWrite` 的 `input.todos`，统计 `completed/总数`；同时兼容 `TaskCreate/TaskUpdate`（用 task id 维护状态表）。

**健壮性**：每个 transcript 记录 `(offset, mtime)` 增量读取；单行解析失败就跳过；文件不存在或被占用就跳过本轮；循环体整体包 `try/except` 并记日志，线程不退出。

### 6.4 修改 `transport\http_server.py`

- `api_status()` 合并三部分数据：hook 会话表（state/act）、`cc_info` 缓存（name/mdl/ctx/td/tt）、全局 quota。
- 排序：沿用 `_CC_PRIORITY`，同优先级按 `updated_at` 倒序。
- 新增 `_safe_utf8(s, max_bytes)`。
- `/api/cc-status GET` 输出完整字段，便于调试。

### 6.5 `config\default_config.yaml` 新增

```yaml
cc:
  spool_dir: ""            # 留空 = %LOCALAPPDATA%\PCDash\cc
  name_ascii_only: true    # P2 换上中文字库后改为 false
  scan_interval: 2
  transcript_max_read: 2097152
```

---

## 七、ESP32 固件设计

### 7.1 数据模型 `data_model.h`（只增不改）

```mermaid
classDiagram
    class CCStatus {
        char state[12]
        int count
        bool valid
        CCSession sessions[6]
        int session_count
        int ownerPC
        +uint8_t ver
        +CCQuota quota
    }
    class CCSession {
        char id[10]
        char state[12]
        +char name[32]
        +char act[32]
        +char mdl[12]
        +int8_t ctx
        +uint8_t td
        +uint8_t tt
        +uint16_t age
    }
    class CCQuota {
        +bool valid
        +uint8_t h5
        +uint8_t d7
        +uint32_t h5s
        +uint32_t d7s
        +unsigned long recvMs
        +uint16_t age
    }
    CCStatus "1" *-- "6" CCSession
    CCStatus "1" *-- "1" CCQuota
```

（带 `+` 的是新增字段。）新增约 0.6KB 的 .bss。

### 7.2 解析 `serial_recv.ino`

- 在现有 cc 分支的 sessions 循环里多读几个字段，全部带默认值（`s["name"] | ""`）。
- `q` 存在时 `quota.valid=true` 并记录 `recvMs=millis()`，否则 `valid=false`。
- ownerPC 规则和加锁范围不变。

### 7.3 UI：重写 `cc_screen.cpp` 的布局（入口和生命周期不变）

```
 0 ┌────────────────────────────────────────────┐
   │ Claude Code            Opus 5.5    [<Back] │ 标题栏 16px
17 ├────────────────────────────────────────────┤
   │ ● PCDash                            BUSY   │ 焦点会话卡片
   │   Edit app_binddata.cpp                    │ (约 86px)
   │   TODO ██████░░░░░ 3/7    CTX ███░░ 42%   │
104├────────────────────────────────────────────┤
   │ 5H  65% left ███████████░░░░░   2h13m      │ 额度区（横条）
   │ 7D  88% left ██████████████░░   3d04h      │ (约 44px)
150├────────────────────────────────────────────┤
   │ ● #2 esp-tools   thinking   1/4      12s   │ 其他会话
   │ ● #3 docs        idle       --       3m    │ (可滚动，每行 22px)
240└────────────────────────────────────────────┘
```

| 区域 | 控件 | 规则 |
|---|---|---|
| 焦点卡片 | 状态圆点 + 名称（yahei14）+ 状态文字（`_state_color`）+ 动作 label（`LONG_DOT`）+ 2 个 `lv_bar` | 没有 todo 时隐藏 TODO 条；`ctx=-1` 时显示 `--` |
| 额度区 | 2 × (label + `lv_bar` + 倒计时 label) | 剩余 >50% 绿、20–50% 黄、<20% 红；`age>600s` 时变灰并标 `stale`；`!valid` 时显示 `--` |
| 其他会话 | flex 列容器，每行 1 个圆点 + 3 个 label | 只在会话数量变化时重建（沿用 `_built_count`） |
| 无会话 | 居中提示 `No active CC sessions`，额度区照常显示 | 额度是账户级数据 |

**刷新策略：**

- 每个控件缓存上次的值，变化时才调用 `set_text`、`set_value` 或 `set_style`。
- 倒计时每秒才算一次：`h5s - (millis() - recvMs) / 1000`，最小到 0。
- 所有更新仍在 `app_binddata_update()` 的锁内完成，不新增锁。

**字体：**

- P1：固定文字全部用 ASCII（montserrat_12/14），会话名用 yahei14，服务端保证是 ASCII，不需要重新生成字库。
- P2：用 lv_font_conv 生成 GB2312 常用 3500 字的 14px 1bpp 字库（Flash 约 150–200KB），然后关掉 `name_ascii_only`。

### 7.4 不改动的部分（回归时重点确认）

`cc_led.ino`、`data_hub.ino`（ownerPC 和超时清理）、主屏绑定、串口通道、多 PC 切换。

---

## 八、稳定性设计

| 风险点 | 措施 |
|---|---|
| statusLine 卡顿或报错影响 CC | 只写本地文件，吞掉所有异常；HUD 子进程 2s 超时；stdout 一定有输出 |
| 解析大 transcript 卡住服务端 | 独立线程，增量 offset 读取，每轮限读 2MB，Flask 只读缓存 |
| Windows 文件被占用、读到半行 | 共享读打开；不完整的最后一行留到下次；spool 原子替换写入 |
| 额度数据过期 | 超过 `resets_at` 自动归零；ESP 根据 `age` 显示 stale 或变灰 |
| UTF-8 截断乱码 | 服务端按字符边界截断，长度上限小于 ESP 字段长度 |
| 新旧版本混用 | 只新增字段 + `v:2`；ESP 所有字段都有默认值 |
| LVGL 内存 | CC 屏按需创建、退出销毁；约 40 个控件，预计 6–8KB；创建后打印 `lv_mem_monitor` 确认余量 |
| 部署拷贝不一致 | 每次修改 `cc_hook.py` / `cc_statusline.py` 后执行同步命令覆盖 `D:\ClaudeHook` |

---

## 九、实施阶段

```mermaid
flowchart LR
    P0[P0 抓取真实样本<br/>确认字段] --> P1S[P1 服务端<br/>包装器/hook/collector/v2 协议]
    P1S --> P1F[P1 固件<br/>数据模型/解析/CC 屏]
    P1F --> P2[P2 中文字库]
    P2 --> P3[P3 主屏额度/点选焦点]
```

| 阶段 | 内容 | 涉及文件 |
|---|---|---|
| **P0** | 临时让包装器把 stdin 落盘，同时保存一份 transcript 样本，确认自定义标题和摘要的记录类型、Todo 用的是 TodoWrite 还是 Task 工具、`rate_limits` 的实际结构 | 只用临时脚本，不改仓库 |
| **P1-服务端** | 包装器、hook 扩展、collector、`/api/status` v2、配置项、transcript 解析单元测试 | `cc_statusline.py`(新)、`cc_hook.py`、`collector\cc_info.py`(新)、`transport\http_server.py`、`main.py`、`default_config.yaml`；**同步到 `D:\ClaudeHook`** |
| **P1-固件** | 数据模型、解析、CC 屏新布局 | `data_model.h`、`serial_recv.ino`、`cc_screen.cpp` |
| **P2** | GB2312 中文字库，关闭 `name_ascii_only` | 字库文件、`cc_screen.cpp`、配置 |
| **P3（可选）** | 主屏 `[CC-2 65%]`、点击列表行切换焦点会话 | `app_binddata.cpp`、`cc_screen.cpp` |
| **配置** | `~\.claude\settings.json` 的 statusLine 改为 `D:\ClaudeHook\cc_statusline.py` 包装器（先备份） | 用户配置 |

---

## 十、验证清单

1. 运行 `curl http://127.0.0.1:18266/api/cc-status`，检查字段是否齐全、截断是否正确。
2. 同时开 2 个 CC 会话，检查焦点会话和排序；关掉服务端时 CC 和 HUD 仍正常。
3. 旧固件 + 新服务端、新固件 + 旧服务端，两种组合都不崩。
4. 回归：LED 和音频跳变、主屏刷新、多 PC 切换、串口模式、ownerPC 超时清空。
5. CC 屏停留 1 小时以上，观察 `lv_mem_monitor` 和堆内存，确认没有泄漏。
6. 检查 `D:\ClaudeHook` 下的脚本和仓库源码一致（例如用 `Get-FileHash` 对比）。
