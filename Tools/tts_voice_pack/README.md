# PCDash 多方言 TTS 语音包生成工具 (`tts_voice_pack`)

> **变更记录**  
> 日期：2026-11-27  
> 修改模型：Gemini  
> 变更内容：新建基于 `edge-tts` + `ffmpeg` 的离线 MP3 语音包批处理工具，支持三场景多方言随机语音与防社死极简音同步构建。

---

## 一、 工作流程架构

```mermaid
flowchart LR
    V["voices.json<br/>24 条多方言/外语台词配置"] --> S["generate_voices.py"]
    S -->|asyncio + 并发重试| TTS["edge-tts 微软 Neural 语音合成"]
    S -->|ADSR 暖音泛音合成| SY["极简防社死音效 + 场景前奏"]
    TTS --> FF["ffmpeg 小喇叭后期处理<br/>(250Hz高通 / 去首尾静音 / R128响度统一)"]
    SY --> FF
    FF --> P1["docs/audio_mp3/pack_plain/<br/>纯人声直出版 (27首)"]
    FF --> P2["docs/audio_mp3/pack_with_chime/<br/>前奏叮咚+人声版 (27首)"]
    S -->|自动同步| DOC["docs/MP3语音提示词库.md"]
```

---

## 二、 环境初始化（使用 `uv` + 国内镜像）

本工具需要本地已安装 `uv` 和 `ffmpeg`。在 PowerShell 7 下执行以下命令创建独立虚拟环境（不污染系统 Python）：

```powershell
cd d:\code\esp\PCDash\Tools\tts_voice_pack

# 1. 创建虚拟环境
uv venv .venv

# 2. 使用阿里云镜像安装依赖
uv pip install --python .venv\Scripts\python.exe -i https://mirrors.aliyun.com/pypi/simple -r requirements.txt
```

---

## 三、 常用运行指令

### 1. 全量生成两套语音包并同步文档

```powershell
.venv\Scripts\python.exe generate_voices.py
```

### 2. 微调台词后仅增量重生成指定编号

如果你修改了 `voices.json` 中某几条台词（例如 `103` 和 `302`），可以跳过其余条目只重生成指定编号，速度快很多：

```powershell
.venv\Scripts\python.exe generate_voices.py --only 103,302
```

### 3. 查看可用参数

```powershell
.venv\Scripts\python.exe generate_voices.py --help
```

- `--config`：自定义台词 JSON 路径（默认同目录 `voices.json`）
- `--out`：自定义输出根目录（默认 `../../docs/audio_mp3`）
- `--only`：按编号逗号分隔增量生成（如 `101,203,305`，含 `1,2,3` 可单独更新极简音）
- `--export-doc`：指定输出词库文档路径（默认 `../../docs/MP3语音提示词库.md`）
- `--no-doc`：跳过刷新 Markdown 文档

---

## 四、 如何新增或扩充语音条数

1. 打开 `voices.json`，按分段规范追加条目：
   - 成功场景：`109`, `110`, ...（最多支持到 `199`）
   - 工作场景：`209`, `210`, ...（最多支持到 `299`）
   - 告警场景：`309`, `310`, ...（最多支持到 `399`）
2. 执行 `edge-tts --list-voices` 可随时查询微软当前支持的最新 `Voice` 名称。
3. 重新运行 `.venv\Scripts\python.exe generate_voices.py` 生成 MP3 并拷贝至 TF 卡根目录。
4. 在串口监视器向 ESP32 发送 `VOICECOUNT:<成功数>,<工作数>,<告警数>`（如 `VOICECOUNT:10,8,9`），无需重新编译烧录固件即可生效。

