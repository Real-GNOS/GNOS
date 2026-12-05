/**
 * Pure prompt construction for small language models.
 *
 * Everything here is deterministic: no model calls, no I/O, no session reads.
 * The plugin's job is to turn an open-ended request into a small, ordered set
 * of instructions a 0.5B-6B model can actually follow.
 *
 * @module dsh-lower-model/prompt
 */

/** One-line hints for tools that ship with the Harness; unknown tools fall back to their description. */
const TOOL_HINTS = Object.freeze({
  bash: ['run a shell command', '运行 shell 命令'],
  read: ['read a text file', '读取文本文件'],
  write: ['create or replace a whole file', '创建或覆盖整个文件'],
  edit: ['replace exact text in a file', '把文件中的指定文本替换掉'],
  glob: ['find files by name pattern', '按文件名模式查找文件'],
  grep: ['search file contents by pattern', '按内容搜索文件'],
  ask_user_question: ['ask the user when the request is unclear', '需求不清楚时询问用户'],
  working_directory: ['show or change the working directory', '查看或切换工作目录'],
  read_image: ['read an image file', '读取图片文件'],
  present: ['mark files as final deliverables', '把文件标记为最终交付物'],
  todo_write: ['record a short task list', '记录一个简短的任务清单'],
  web_search: ['search the web', '搜索网页'],
  web_fetch: ['fetch a URL as text', '抓取网页内容'],
  skill: ['load extra instructions by name', '按名称加载额外说明'],
  job_list: ['list background jobs', '列出后台任务'],
  job_output: ['read a background job result', '读取后台任务结果'],
})

const INTENT_LABELS = Object.freeze({
  DEBUG: ['debug and fix', '定位并修复问题'],
  RUN: ['run and check the result', '运行并检查结果'],
  EXPLAIN: ['explain the cause', '解释原因'],
  BUILD: ['implement the request', '实现需求'],
  TASK: ['complete the request', '完成需求'],
})

const INTENT_RULES = Object.freeze([
  ['DEBUG', /(报错|错误|失败|崩溃|不工作|修复|修一下|排查|bug|error|exception|traceback|crash|fail(?:ed|ure)?|broken|fix)/i],
  ['RUN', /(运行|执行|跑一下|跑个|编译|构建|测试|make|run|execute|build|test)/i],
  ['EXPLAIN', /(解释|为什么|为啥|怎么|如何|原理|explain|why|how|what does|walk me through)/i],
  ['BUILD', /(实现|添加|新增|创建|写一个|写个|做一个|做下|改造|add|implement|create|write|build|generate|refactor)/i],
])

const CJK = /[\u3400-\u4dbf\u4e00-\u9fff\uf900-\ufaff]/g

/**
 * Pick a card language from the request itself.
 * @param {string} text - the user's request.
 * @returns {'zh' | 'en'} `zh` when the request contains at least two CJK characters.
 */
export function detectLanguage(text) {
  const cjk = (String(text).match(CJK) ?? []).length
  return cjk >= 2 ? 'zh' : 'en'
}

/**
 * Classify the request into one small intent vocabulary.
 * @param {string} text - the user's request.
 * @returns {'DEBUG' | 'RUN' | 'EXPLAIN' | 'BUILD' | 'TASK'} the first matching intent, in rule order.
 */
export function classifyIntent(text) {
  const source = String(text)
  for (const [intent, pattern] of INTENT_RULES) {
    if (pattern.test(source)) return intent
  }
  return 'TASK'
}

/**
 * Extract file-like paths mentioned in the request.
 *
 * This is deliberately conservative: the token needs a path segment and a
 * letter-led extension, so version numbers such as `1.5` and prose `i.e` do
 * not become bogus "files".
 * @param {string} text - the user's request.
 * @param {number} limit - maximum number of distinct paths to return.
 * @returns {string[]} paths in first-mention order.
 */
export function extractPaths(text, limit = 4) {
  if (limit <= 0) return []
  const pattern =
    /(?:^|[\s`'"([{（《])((?:\.{1,2}\/)?(?:[\w@+.-]+\/)*[\w@+-]+\.(?:[A-Za-z][A-Za-z0-9]{0,7}))(?=$|[\s`'",;:)\]})）》，。：；])/g
  const found = []
  for (const match of String(text).matchAll(pattern)) {
    const path = match[1]
    if (path.length > 120) continue
    if (/^\d+(?:\.\d+)+$/.test(path)) continue
    if (!found.includes(path)) found.push(path)
    if (found.length >= limit) break
  }
  return found
}

/**
 * Parameters worth showing for well-known tools. Optional advanced fields
 * (`sandbox_permissions`, `justification`, `timeoutMs`, …) stay out of the
 * compact manual: a small model should see the shortest correct call shape.
 */
const TOOL_PARAMS = Object.freeze({
  bash: ['command', 'workdir'],
  read: ['file_path', 'offset', 'limit'],
  write: ['file_path', 'content'],
  edit: ['file_path', 'old_string', 'new_string', 'replace_all'],
  glob: ['pattern', 'path'],
  grep: ['pattern', 'path', 'include'],
  ask_user_question: ['questions'],
  working_directory: ['cd'],
  read_image: ['file_path'],
  present: ['files'],
  todo_write: ['todos'],
  web_search: ['queries'],
  web_fetch: ['url'],
  skill: ['name'],
})

/**
 * Render one compact tool line from a model-facing tool schema.
 * @param {{ name: string, description?: string, parameters?: Record<string, unknown> }} tool - one visible tool.
 * @param {'en' | 'zh'} lang - hint language.
 * @returns {string} a single `- name(params): hint` line.
 */
export function renderToolLine(tool, lang) {
  const schema = tool.parameters && typeof tool.parameters === 'object' ? tool.parameters : {}
  const properties = schema.properties && typeof schema.properties === 'object' ? Object.keys(schema.properties) : []
  const required = new Set(Array.isArray(schema.required) ? schema.required : [])
  const curated = TOOL_PARAMS[tool.name]
  const selected = curated === undefined
    ? [...properties.filter((name) => required.has(name)), ...properties.filter((name) => !required.has(name)).slice(0, 2)]
    : curated.filter((name) => properties.includes(name) || required.has(name))
  const parameters = selected.map((name) => (required.has(name) ? name : `${name}?`))
  const hintIndex = lang === 'zh' ? 1 : 0
  const hint = TOOL_HINTS[tool.name]?.[hintIndex] ?? firstSentence(tool.description)
  return `- ${tool.name}(${parameters.join(', ')}): ${hint}`
}

/** First sentence of a description, bounded for a small context window. */
function firstSentence(description) {
  if (typeof description !== 'string') return ''
  const text = description.replace(/\s+/g, ' ').trim()
  if (text.length === 0) return ''
  const stop = text.search(/[.。!！?？]\s/)
  const sentence = stop > 0 ? text.slice(0, stop + 1) : text
  return sentence.length > 90 ? `${sentence.slice(0, 89)}…` : sentence
}

/** Example argument literals for the call-format section, keyed by parameter name. */
const SAMPLE_VALUES = Object.freeze({
  command: '"ls -la"',
  file_path: '"path/to/file"',
  path: '"path/to/dir"',
  workdir: '"."',
  content: '"file content"',
  old_string: '"old text"',
  new_string: '"new text"',
  pattern: '"*.js"',
  include: '"*.ts"',
  url: '"https://example.com"',
  queries: '["search terms"]',
  cd: '"path/to/dir"',
  name: '"skill-name"',
  offset: '1',
  limit: '200',
  replace_all: 'false',
})

/** Tool names that make the clearest first examples, in preference order. */
const CALL_EXAMPLE_ORDER = Object.freeze(['bash', 'read', 'edit', 'write'])

/** One JSON-literal placeholder for a required parameter. */
function sampleValue(name, schema) {
  const known = SAMPLE_VALUES[name]
  if (known !== undefined) return known
  const type = schema && typeof schema === 'object' ? schema.type : undefined
  if (type === 'number' || type === 'integer') return '0'
  if (type === 'boolean') return 'false'
  if (type === 'array') return '[]'
  if (type === 'object') return '{}'
  return '"..."'
}

/**
 * Render concrete "tool name + arguments object" examples.
 *
 * Small models do not know the call shape by heart; big models infer it. The
 * examples are built from the schemas the model actually received, so they
 * never mention a tool or argument that is not callable.
 * @param {readonly { name: string, description?: string, parameters?: Record<string, unknown> }[]} tools - visible tools.
 * @param {'en' | 'zh'} lang - hint language.
 * @returns {string} up to two example lines, or an empty string.
 */
export function renderCallExamples(tools, lang) {
  const byName = new Map(tools.map((tool) => [tool.name, tool]))
  const preferred = CALL_EXAMPLE_ORDER.filter((name) => byName.has(name))
  const remaining = tools
    .map((tool) => tool.name)
    .filter((name) => !preferred.includes(name) && name !== 'ask_user_question')
  const picks = [...preferred, ...remaining].slice(0, 2)
  const hintIndex = lang === 'zh' ? 1 : 0
  const lines = []
  for (const name of picks) {
    const tool = byName.get(name)
    if (tool === undefined) continue
    const schema = tool.parameters && typeof tool.parameters === 'object' ? tool.parameters : {}
    const properties = schema.properties && typeof schema.properties === 'object' ? schema.properties : {}
    const required = Array.isArray(schema.required) ? schema.required.filter((key) => key in properties) : []
    if (required.length === 0) continue
    const args = required.slice(0, 3).map((key) => `${JSON.stringify(key)}: ${sampleValue(key, properties[key])}`)
    const hint = TOOL_HINTS[name]?.[hintIndex] ?? name
    lines.push(`${hint} → ${name} {${args.join(', ')}}`)
  }
  return lines.map((line) => `- ${line}`).join('\n')
}

const MANUAL_EN = `# SMALL MODEL MODE

You are a coding agent working in a terminal workspace. Follow these rules exactly.

## RULES
1. Call one tool at a time. Wait for its result before the next call.
2. Read a file before you change it. Never invent file contents.
3. Use exact paths. Relative paths start at the working directory in the runtime context.
4. Never repeat a tool call with the same arguments. If it failed, change the arguments.
5. If the request is ambiguous, call ask_user_question. Do not guess.
6. Never run destructive commands (rm -rf, git reset --hard, git clean, mkfs) without explicit permission.
7. Use only the tools listed below. Never invent a tool name or argument.
8. When the task is done, stop calling tools and answer in 1-3 short sentences, in the user's language.

## TOOLS
{{tools}}

## HOW TO CALL A TOOL
A tool call is an action, not a chat reply. Send it through the tool interface: one tool name and one JSON arguments object.

{{examples}}

- One tool per step; wait for its result before the next.
- Use only the tool names listed above.
- Arguments must match the tool's schema exactly.
- Never print a tool call as text, and never write a JSON object with "name" and "arguments".
- After the result, decide the next step. When the task is done, reply in plain text with no JSON.`

const MANUAL_ZH = `# 小模型模式

你是一个在终端工作区里干活的编程助手。严格遵守以下规则。

## 规则
1. 一次只调用一个工具，等到结果后再决定下一步。
2. 修改文件前先读取它，绝不编造文件内容。
3. 使用准确路径；相对路径以运行时上下文里的工作目录为准。
4. 不要用相同参数重复调用工具；上次失败就换参数。
5. 需求不明确时调用 ask_user_question 询问，不要猜测。
6. 未经明确许可，不执行破坏性命令（rm -rf、git reset --hard、git clean、mkfs）。
7. 只使用下面列出的工具，不要编造工具名或参数。
8. 任务完成后停止调用工具，用 1-3 句话回答，语言与用户一致。

## 工具
{{tools}}

## 如何调用工具
工具调用是一个动作，不是聊天回复。通过工具接口发送：一个工具名 + 一个 JSON 参数对象。

{{examples}}

- 每步只调用一个工具，等到结果再继续。
- 只能使用上面列出的工具名。
- 参数必须严格符合该工具的 schema。
- 不要把工具调用写成文字，也不要在回复里写带 "name" 和 "arguments" 的 JSON。
- 拿到结果后决定下一步；任务完成后用纯文本回答，不要输出 JSON。`

/** Maximum number of top-level JSON objects inspected in one response. */
const MAX_SCANNED_OBJECTS = 16

/**
 * Yield the top-level JSON objects embedded in a string, in order.
 *
 * Small models often emit a call followed by invented fragments (an imagined
 * tool result, a copied schema description). Scanning balanced objects finds
 * the call without requiring the whole reply to be one object.
 * @param {string} text - text starting at a `{`.
 * @yields {unknown} each parseable top-level object.
 */
function* jsonObjects(text) {
  let cursor = 0
  let seen = 0
  while (cursor < text.length && seen < MAX_SCANNED_OBJECTS) {
    const start = text.indexOf('{', cursor)
    if (start < 0) return
    let depth = 0
    let inString = false
    let escaped = false
    let end = -1
    for (let index = start; index < text.length; index += 1) {
      const char = text[index]
      if (inString) {
        if (escaped) escaped = false
        else if (char === '\\') escaped = true
        else if (char === '"') inString = false
        continue
      }
      if (char === '"') inString = true
      else if (char === '{') depth += 1
      else if (char === '}') {
        depth -= 1
        if (depth === 0) {
          end = index
          break
        }
      }
    }
    if (end < 0) return
    const raw = text.slice(start, end + 1)
    cursor = end + 1
    seen += 1
    try {
      yield JSON.parse(raw)
    } catch {
      // Not JSON; continue at the next candidate.
    }
  }
}

/**
 * Validate one parsed value as a tool-call envelope for this request.
 * @param {unknown} value - a parsed JSON value.
 * @param {readonly { name: string }[]} tools - tool schemas sent with the request.
 * @returns {{ name: string, arguments: string } | undefined} the call, when it names an offered tool.
 */
function toolCallFrom(value, tools) {
  if (value === null || typeof value !== 'object' || Array.isArray(value)) return undefined
  const envelope = /** @type {Record<string, unknown>} */ (value)
  const fn = envelope.function !== null && typeof envelope.function === 'object' ? envelope.function : undefined
  const nested = fn !== null && typeof fn === 'object' ? /** @type {Record<string, unknown>} */ (fn) : undefined
  const name =
    typeof envelope.name === 'string'
      ? envelope.name
      : typeof envelope.tool === 'string'
        ? envelope.tool
        : nested !== undefined && typeof nested.name === 'string'
          ? nested.name
          : undefined
  let args = envelope.arguments ?? envelope.parameters ?? envelope.args ?? nested?.arguments
  if (typeof args === 'string') {
    try {
      args = JSON.parse(args)
    } catch {
      return undefined
    }
  }
  if (typeof name !== 'string' || name.length === 0) return undefined
  if (args === null || typeof args !== 'object' || Array.isArray(args)) return undefined
  if (!tools.some((tool) => tool?.name === name)) return undefined
  return { name, arguments: JSON.stringify(args) }
}

/**
 * Repair the argument shapes small models most often get wrong before a
 * rescued call is executed.
 *
 * Two observed mistakes are covered: a 0-based `offset` for a 1-based field
 * (dropped so the schema default applies), and `ask_user_question` entries
 * that copy `header` but omit `question` or list options as bare strings.
 * @param {string} name - the tool name.
 * @param {Record<string, unknown>} args - parsed arguments from the text call.
 * @param {Record<string, unknown> | undefined} schema - that tool's parameter schema.
 * @returns {Record<string, unknown>} repaired arguments.
 */
export function normalizeRescuedArguments(name, args, schema) {
  const output = { ...args }
  const properties =
    schema !== null && typeof schema === 'object' && schema.properties !== null && typeof schema.properties === 'object'
      ? schema.properties
      : {}

  for (const [key, value] of Object.entries(output)) {
    const property = properties[key]
    if (property === null || typeof property !== 'object') continue
    const spec = /** @type {Record<string, unknown>} */ (property)
    if (
      (spec.type === 'integer' || spec.type === 'number') &&
      typeof value === 'number' &&
      typeof spec.minimum === 'number' &&
      value < spec.minimum
    ) {
      // A 0-based index for a 1-based field: drop it and let the default apply.
      delete output[key]
    }
  }

  if (name === 'ask_user_question' && Array.isArray(output.questions)) {
    output.questions = output.questions.map((entry) => {
      if (entry === null || typeof entry !== 'object' || Array.isArray(entry)) return entry
      const question = { ...entry }
      if (typeof question.question !== 'string' && typeof question.header === 'string') question.question = question.header
      if (Array.isArray(question.options)) {
        question.options = question.options.map((option) => (typeof option === 'string' ? { label: option } : option))
      }
      delete question.id
      delete question.type
      return question
    })
  }

  return output
}

/**
 * Recognize a tool call that a small model wrote as plain text instead of
 * using the provider's tool-call channel.
 *
 * The reply must start with the JSON (optionally after an opening code fence),
 * so prose that merely quotes an example is left alone. Inside that JSON run,
 * the first object naming a tool this request offered wins; trailing invented
 * fragments are ignored.
 * @param {string} text - the model's complete visible text.
 * @param {readonly { name: string }[]} tools - tool schemas sent with the request.
 * @returns {{ name: string, arguments: string } | undefined} a tool name and its JSON argument string.
 */
export function parseTextToolCall(text, tools) {
  if (typeof text !== 'string') return undefined
  const trimmed = text.trim()
  if (trimmed.length === 0) return undefined
  const fence = /^```[a-z]*\s*/i.exec(trimmed)
  const body = fence === null ? trimmed : trimmed.slice(fence[0].length)
  if (!body.startsWith('{')) return undefined
  for (const value of jsonObjects(body)) {
    const call = toolCallFrom(value, tools)
    if (call !== undefined) return call
  }
  return undefined
}

/**
 * Render the small-model operating manual.
 * @param {object} input - manual inputs.
 * @param {'en' | 'zh'} input.language - template language.
 * @param {readonly { name: string, description?: string, parameters?: Record<string, unknown> }[]} input.tools - tools the model may call.
 * @param {string} input.extraInstructions - deployment-specific text appended at the end.
 * @returns {string} the complete system prompt body.
 */
export function renderManual({ language, tools, extraInstructions = '' }) {
  const lang = language === 'zh' ? 'zh' : 'en'
  const lines = tools.length > 0 ? tools.map((tool) => renderToolLine(tool, lang)) : [lang === 'zh' ? '- （无）' : '- (none)']
  const examples = renderCallExamples(tools, lang)
  const template = lang === 'zh' ? MANUAL_ZH : MANUAL_EN
  const body = template
    .replace('{{tools}}', lines.join('\n'))
    .replace('\n\n{{examples}}', examples.length > 0 ? `\n\n${examples}` : '')
  const extra = extraInstructions.trim()
  return extra.length > 0 ? `${body}\n\n## ${lang === 'zh' ? '补充要求' : 'EXTRA REQUIREMENTS'}\n${extra}` : body
}

/**
 * Render the per-turn task card appended after the user's message.
 * @param {object} input - card inputs.
 * @param {'en' | 'zh'} input.language - card language.
 * @param {string} input.request - the user's request text (used for length/files/intent).
 * @param {number} input.maxFiles - maximum number of paths to name.
 * @param {number} input.maxRequestChars - requests longer than this get a scope note.
 * @returns {string} the card text.
 */
export function renderTaskCard({ language, request, maxFiles = 4, maxRequestChars = 4000 }) {
  const lang = language === 'zh' ? 'zh' : 'en'
  const zh = lang === 'zh'
  const intent = classifyIntent(request)
  const files = extractPaths(request, maxFiles)
  const lines = zh
    ? ['[任务卡]', '上面这条用户消息就是本轮唯一的任务。', '', `- 意图: ${INTENT_LABELS[intent][1]}`]
    : ['[TASK CARD]', "The user message above is this turn's only task.", '', `- INTENT: ${INTENT_LABELS[intent][0]}`]

  if (files.length > 0) {
    lines.push(zh ? `- 相关文件: ${files.join('、')}` : `- FILES: ${files.join(', ')}`)
  }
  lines.push(
    zh
      ? '- 规则: 每步只调一个工具 · 先读后改 · 不猜测 · 完成即停'
      : '- RULES: one tool per step · read before edit · no guessing · stop when done',
  )
  if (request.length > maxRequestChars) {
    lines.push(
      zh
        ? '- 注意: 请求较长，本轮只处理第一个具体目标。'
        : '- NOTE: the request is long; handle only its first concrete goal in this turn.',
    )
  }
  lines.push(
    zh
      ? '- 下一步: 只调用一个工具；不需要工具就直接回答。'
      : '- NEXT: call exactly one tool, or answer directly if no tool is needed.',
  )
  return lines.join('\n')
}

/**
 * Compile the configured size patterns once, ignoring malformed ones.
 * @param {readonly string[]} sources - regular expression sources.
 * @returns {RegExp[]} case-insensitive compiled patterns.
 */
export function compilePatterns(sources) {
  const compiled = []
  for (const source of sources) {
    try {
      compiled.push(new RegExp(source, 'i'))
    } catch {
      // normalizeConfig already rejects these; keep runtime tolerant.
    }
  }
  return compiled
}
