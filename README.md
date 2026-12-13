# 编程新手练习器

一个给初学者用的命令行刷题器：题库外置成 JSON，不重新编译就能加题；支持多门语言、错题本、内置教程和可选的 AI 讲解。

用 C++17 + Win32 原生 API 写的，单个 `.exe`，静态链接，不装运行库也能跑。默认编译出来是**图形界面版**（无控制台黑框），另附一个命令行版源码。

## 功能

- **多语言题库**：`题库/<语言>/` 一门语言一个目录（目前自带 C++、C、Python、JavaScript），启动时选语言，菜单里按 `L` 随时切换。
- **四种题型**：选择题、判断题、输出预测、填空题（答案支持 `|` 分隔多个正确写法）。
- **错题本**：答错自动记账，按题干指纹存 key，题目顺序变了也不会错位；答对自动移出。
- **学习模式**：按章分页阅读内置教程，读完可以直接就这一章问 AI。
- **AI 辅教（可选）**：`ai.json` 里填 OpenAI 兼容接口或本地 Ollama，不配也能正常刷题。
- **加题零编译**：改 JSON → 菜单按 `6` 重新加载。

## 目录结构

```
图形界面版.exe      <- 图形界面版（build.ps1 默认产出 practice-gui.exe）
命令行版.exe        <- 命令行版（build.ps1 -Target cli）
ai.json                  ← 首次运行自动生成，AI 配置
错题本.txt                ← 运行后生成
题库/
  C++/      01-基础语法.json  02-变量与运算.json
  C/        01-基础语法.json
  Python/   01-基础语法.json
  JavaScript/01-基础语法.json
  _模板.json                ← 加题模板（下划线开头不参与出题）
学习/
  C++/      01-基础语法.txt … 19-变量作用域.txt
```

## 编译

Windows + MinGW-w64（g++ 13 以上即可）。

```powershell
pwsh -File build.ps1                 # 图形界面版 -> practice-gui.exe
pwsh -File build.ps1 -Target cli     # 命令行版 -> practice.exe
```

手工命令（GUI 版关键是 -mwindows -municode -DUNICODE，少一个就没有窗口或找不到入口）：

```powershell
g++ -std=c++17 -O0 -static -mwindows -municode -DUNICODE -D_UNICODE -finput-charset=UTF-8 -fexec-charset=UTF-8 -Wall -Wextra gui_main.cpp app_res.o -o practice-gui.exe -lwinhttp -lgdi32 -luser32
```

```powershell
g++ -std=c++17 -O0 -static -finput-charset=UTF-8 -fexec-charset=UTF-8 `
    -Wall -Wextra main.cpp app_res.o -o practice.exe -lwinhttp
```

`app_res.o` 是图标资源，用 `windres app.rc -o app_res.o` 生成；不想带图标就把 `app_res.o` 和 `-lwinhttp` 去掉也行（`-lwinhttp` 只有用 AI 辅教才需要）。

内存紧张的机器上建议用 `-O0`，`-O2` 可能让 cc1plus 直接 OOM。

也可以直接跑：

```powershell
pwsh -File build.ps1
```

## 运行

```powershell
.\practice.exe                       # 交互菜单（多语言时先选语言）
.\practice.exe --lang Python         # 直接进 Python
.\practice.exe --lang Python --check # 只校验题库格式
.\practice.exe --all                 # 顺序刷完
.\practice.exe --random 10           # 随机 10 题
.\practice.exe --wrong               # 只刷错题
.\practice.exe --list                # 列出题目
.\practice.exe --lang list           # 列出已配置的语言
```

## 题库格式

一个 `.json` 文件是一个题集，顶层直接是数组，或者 `{"questions": [...]}`：

```json
[
  {
    "type": "选择",
    "topic": "头文件",
    "question": "用 cout 打印文字，必须包含哪个头文件？",
    "options": ["<stdio.h>", "<iostream>", "<string>", "<cmath>"],
    "answer": "B",
    "explain": "cout 和 cin 定义在 iostream 里。"
  },
  {
    "type": "判断",
    "topic": "语句结尾",
    "question": "C 语言每条语句末尾要写分号。",
    "answer": "对"
  }
]
```

- 允许 `//`、`/* */` 注释，允许最后一项多一个逗号（手写题库友好）。
- 字段名中英文都认：`question/题目/题干`、`answer/答案`、`explain/解析`、`topic/知识点`、`options/选项`。
- `answer` 写 `A/B/C/D` 或 `1/2/3/4` 都行；判断题写 `对/错`；填空/输出题多个正确写法用 `|` 分隔。
- 文件名以下划线 `_` 开头的不参与出题（当模板用）。

### 加一门新语言

1. 建 `题库/Rust/`，往里放 `01-基础语法.json`；
2. 想带教程就建 `学习/Rust/`，放 `01-xxx.txt`，格式：第一行 `# 标题`，第二行 `来源：...`，之后是正文；
3. 重开程序，语言列表里就会出现它。不用改一行 C++。

## AI 辅教

`ai.json`（exe 同目录，首次运行自动生成）：

```jsonc
{
  "provider": "openai",                    // openai = 任何兼容 OpenAI 的服务；ollama = 本地
  "base_url": "https://api.example.com",   // ollama 预置 http://127.0.0.1:11434
  "model": "your-model",
  "api_key": "sk-...",
  "timeout_sec": 15,
  "context_chars": 1200,                   // 发给 AI 的教程原文长度上限
  "enabled": true
}
```

- `provider: ollama` 走 `{base_url}/api/chat`，`openai` 走 `{base_url}/v1/chat/completions`。
- 本地跑大模型很吃内存，7B 量化模型加载就要几个 G；机器不够就别开 ollama，填个在线接口更省事。
- `enabled: false` 则完全不发请求，刷题功能不受影响。

## 关于内置教程

`学习/` 里的教程文本是为了离线阅读抓取的第三方内容（菜鸟教程 runoob.com），**没有随仓库分发**，也请不要二次分发。想自己生成一份：

```powershell
pwsh -File fetch-tutorial.ps1
```

脚本会抓取并清洗 17–19 章 C++ 基础教程，落到 `学习/C++/`，仅限个人学习使用。抓取规则依赖对方页面结构，页面改版后可能需要调整选择器。

## License

MIT，见 [LICENSE](LICENSE)。