# AI 协作来源（provenance）

本文件记录 GNOS 的代码与命名分别来自哪个模型，以及**哪些能在 git 里复核、哪些只是作者追述**。
两类必须分开写，否则“可复核”就成了口号。

- **A 类（可复核）**：`git log` 的 `Co-Authored-By` / 提交正文里能查到的。
- **B 类（作者追述）**：代码入库前项目还没名字、或作者要求用本名提交，git 里查不到，
  只有作者记得。B 类不冒充证据。

## 一、按子系统的来源

| 子系统 / 里程碑 | 模型 | 备注 |
|---|---|---|
| 内核起始 | **DeepSeek V4 Flash-0731** | 项目当时还没名字，这段代码未入库（B 类） |
| 网络栈 | **Kimi K3** | B 类 |
| TTY + 完整 termios、跑起 bash、更名 GNOS | **Kimi K3 阶段** | 作者把这几个里程碑与网络栈记在一句里；若实际模型不同，改这一格即可（B 类） |
| 从 Limine 启动 | **Hy 3** | 按作者要求直接用作者本人名字提交，**git 里无该模型署名**（B 类） |
| “GNOS 贡献者”这个名字 | **豆包** | 命名，不是代码（B 类） |
| 跑起 Systemd | **Qwen 4** | B 类；对应提交见 `fix(systemd): …` 系列 |
| DRM 起始（现存旧文件） | **DeepSeek V4 Pro-0813** | 即 `src/drm/` 那批旧文件（B 类） |

## 二、git 里实际能查到的（A 类）

```bash
git log --format=%B | grep -i co-authored | sort | uniq -c | sort -rn
```

当前结果：

| 次数 | trailer |
|---|---|
| 29 | `Hy4 flash Free <noreply@opencode.ai>` |
| 9 | `AtomCode (Qwen4-35B-A3B) <noreply@atomgit.com>` |
| 3 | `My <noreply@ggg.com>`（无名占位，不算模型署名） |
| 2 | `AtomCode (deepseek-v4-flash) <noreply@atomgit.com>` |
| 1 | `AtomCode (glm5.3-flash) <noreply@atomgit.com>` |

两点容易读错：

1. `opencode.ai` 是**工具域名**，不是模型名。那 29 条只能证明“经由 opencode 提交”，
   模型身份需要作者确认（与上表的 Hy 3 是否同一家，待作者核准后在本文件写明）。
2. `Co-Authored-By` 只覆盖“提交时愿意署名的模型”。DeepSeek V4 Flash-0731（项目命名前）、
   Hy 3（用本名提交）都不在其中，**所以不能拿 trailer 统计反推“全部参与模型”**。

## 三、御三家

`Gemini / Claude / GPT / ChatGPT / OpenAI / Anthropic` 在 202 条提交与 `src/` 全部源码中
**零命中**：

```bash
git log --format='%an|%ae|%B' | grep -iE 'gemini|claude|gpt-|chatgpt|openai|anthropic'
grep -rIl -iE 'gemini|claude|chatgpt|openai|anthropic' src/
```

注意这条只在“AI 沉浸式编程”前提下才有意义——任何人类写的内核也满足它。

## 四、已知的口径缺口

- 本文件与 README 都**不**声称“所有协作 100% 署名”。Hy 3 未署名是作者的决定，
  如实写在这里，比在 README 里说“一条没删”更耐查。
- 仓库里仍有非内核内容（`VibeOS/`、`cot/`、`dsh-lower-model/`、`downloads/`）会在
  `grep -ri claude` 时命中；它们**不属于内核实现**，是待清理的残留。
