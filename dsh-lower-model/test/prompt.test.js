import test from 'node:test'
import assert from 'node:assert/strict'

import {
  classifyIntent,
  compilePatterns,
  detectLanguage,
  extractPaths,
  normalizeRescuedArguments,
  parseTextToolCall,
  renderManual,
  renderTaskCard,
  renderToolLine,
} from '../lib/prompt.js'

const TOOLS = [
  {
    name: 'bash',
    description: 'Execute a bash command and return its stdout/stderr.',
    parameters: {
      type: 'object',
      properties: { command: { type: 'string' }, workdir: { type: 'string' } },
      required: ['command'],
    },
  },
  {
    name: 'custom_tool',
    description: 'Do something specific. Then do more.',
    parameters: { type: 'object', properties: { value: { type: 'string' } } },
  },
]

test('detectLanguage prefers Chinese for CJK requests', () => {
  assert.equal(detectLanguage('帮我看看这个报错'), 'zh')
  assert.equal(detectLanguage('fix this build error'), 'en')
  assert.equal(detectLanguage(''), 'en')
  assert.equal(detectLanguage('修复 bug'), 'zh')
})

test('classifyIntent uses the first matching rule', () => {
  assert.equal(classifyIntent('编译报错了，帮我修一下'), 'DEBUG')
  assert.equal(classifyIntent('运行 make 然后看结果'), 'RUN')
  assert.equal(classifyIntent('解释一下这里的原理'), 'EXPLAIN')
  assert.equal(classifyIntent('实现一个解析函数'), 'BUILD')
  assert.equal(classifyIntent('hello there'), 'TASK')
})

test('extractPaths keeps file-like tokens only', () => {
  assert.deepEqual(extractPaths('看看 src/main.c 和 Makefile，版本 1.5 不用管'), ['src/main.c'])
  assert.deepEqual(extractPaths('edit `a/b.py` then `c.h`', 1), ['a/b.py'])
  assert.deepEqual(extractPaths('this is 1.5 and i.e. prose'), [])
})

test('renderToolLine shows required and optional parameters', () => {
  assert.equal(
    renderToolLine(TOOLS[0], 'en'),
    '- bash(command, workdir?): run a shell command',
  )
  assert.equal(
    renderToolLine(TOOLS[1], 'en'),
    '- custom_tool(value?): Do something specific.',
  )
  assert.equal(renderToolLine(TOOLS[0], 'zh'), '- bash(command, workdir?): 运行 shell 命令')
})

test('renderManual fills the tool block, teaches the call shape, and appends extra instructions', () => {
  const manual = renderManual({
    language: 'en',
    tools: TOOLS,
    extraInstructions: 'Never edit package.json.',
  })
  assert.match(manual, /^# SMALL MODEL MODE/)
  assert.match(manual, /- bash\(command, workdir\?\)/)
  assert.ok(!manual.includes('{{tools}}'))
  assert.ok(!manual.includes('{{examples}}'))
  assert.match(manual, /## HOW TO CALL A TOOL/)
  assert.match(manual, /- run a shell command → bash \{"command": "ls -la"\}/)
  assert.match(manual, /## EXTRA REQUIREMENTS\nNever edit package\.json\./)
})

test('renderManual without tools says none and drops the example block', () => {
  const manual = renderManual({ language: 'zh', tools: [] })
  assert.match(manual, /- （无）/)
  assert.ok(!manual.includes('{{examples}}'))
  assert.match(manual, /## 如何调用工具/)
})

test('both manuals forbid writing a tool call as text JSON', () => {
  assert.match(
    renderManual({ language: 'en', tools: TOOLS }),
    /Never print a tool call as text, and never write a JSON object with "name" and "arguments"\./,
  )
  assert.match(
    renderManual({ language: 'zh', tools: TOOLS }),
    /不要把工具调用写成文字，也不要在回复里写带 "name" 和 "arguments" 的 JSON。/,
  )
})

test('renderTaskCard frames the request without copying it', () => {
  const card = renderTaskCard({
    language: 'zh',
    request: '帮我修复 src/main.c 的编译错误',
  })
  assert.match(card, /^\[任务卡\]/)
  assert.match(card, /上面这条用户消息就是本轮唯一的任务/)
  assert.match(card, /意图: 定位并修复问题/)
  assert.match(card, /相关文件: src\/main\.c/)
  assert.ok(!card.includes('src/main.c 的编译错误'))
})

test('renderTaskCard notes a long request and omits files when none exist', () => {
  const card = renderTaskCard({
    language: 'en',
    request: 'x'.repeat(500),
    maxRequestChars: 100,
  })
  assert.match(card, /NOTE: the request is long/)
  assert.ok(!card.includes('FILES:'))
  assert.match(card, /INTENT: complete the request/)
})

test('compilePatterns ignores malformed sources', () => {
  const compiled = compilePatterns(['(', '0\\.5b'])
  assert.equal(compiled.length, 1)
  assert.equal(compiled[0].test('qwen2.5:0.5b'), true)
})

test('parseTextToolCall recognizes a text-form call', () => {
  const tools = [{ name: 'read' }]
  const expected = { name: 'read', arguments: '{"file_path":"/x"}' }
  assert.deepEqual(parseTextToolCall('{"name":"read","arguments":{"file_path":"/x"}}', tools), expected)
  assert.deepEqual(
    parseTextToolCall('```json\n{"name":"read","arguments":{"file_path":"/x"}}\n```', tools),
    expected,
  )
  // `tool` / `args` aliases and stringified arguments.
  const aliased = JSON.stringify({ tool: 'read', args: JSON.stringify({ file_path: '/x' }) })
  assert.deepEqual(parseTextToolCall(aliased, tools), expected)
  // OpenAI-style nested function envelope.
  const nested = JSON.stringify({ function: { name: 'read', arguments: { file_path: '/x' } } })
  assert.deepEqual(parseTextToolCall(nested, tools), expected)
})

test('parseTextToolCall leaves ordinary JSON and unknown tools alone', () => {
  const tools = [{ name: 'read' }]
  assert.equal(parseTextToolCall('{"name":"complete_request","arguments":{}}', tools), undefined)
  assert.equal(parseTextToolCall('{"name":"Qwen2.5-coder","arguments":{}}', tools), undefined)
  assert.equal(parseTextToolCall('{"file_path":"/x"}', tools), undefined)
  assert.equal(parseTextToolCall('I will read it: {"name":"read","arguments":{}}', tools), undefined)
  assert.equal(parseTextToolCall('{"name":"read","arguments":[]}', tools), undefined)
  assert.equal(parseTextToolCall('not json', tools), undefined)
  assert.equal(parseTextToolCall('', tools), undefined)
})

test('parseTextToolCall recovers a call followed by invented fragments', () => {
  // The exact shape qwen2.5-coder:0.5b produced: a call, an imagined result,
  // then a copied schema description.
  const text =
    '{"name": "ask_user_question", "arguments": {"questions":[{"header":"Which file is the text file you are trying to read?","id":"file_path","multi_select":false,"options":["file_path"],"type":"object"}]}}\n' +
    '{"response":"Please provide the file path of the text file you are trying to read."}\n' +
    '{"description":"Questions to ask the user before continuing."}'
  const call = parseTextToolCall(text, [{ name: 'ask_user_question' }])
  assert.equal(call?.name, 'ask_user_question')
  assert.equal(JSON.parse(call.arguments).questions[0].header, 'Which file is the text file you are trying to read?')
})

test('parseTextToolCall skips a leading non-call object', () => {
  const text = '{"response":"invented"}\n{"name":"read","arguments":{"file_path":"/x"}}'
  assert.deepEqual(parseTextToolCall(text, [{ name: 'read' }]), {
    name: 'read',
    arguments: '{"file_path":"/x"}',
  })
})

test('normalizeRescuedArguments repairs the observed argument mistakes', () => {
  const readSchema = {
    type: 'object',
    properties: {
      file_path: { type: 'string' },
      offset: { type: 'integer', minimum: 1 },
      limit: { type: 'integer', minimum: 1 },
    },
  }
  assert.deepEqual(normalizeRescuedArguments('read', { file_path: '/x', offset: 0, limit: 2000 }, readSchema), {
    file_path: '/x',
    limit: 2000,
  })

  const askSchema = { type: 'object', properties: { questions: { type: 'array' } } }
  assert.deepEqual(
    normalizeRescuedArguments(
      'ask_user_question',
      { questions: [{ header: 'Which file?', id: 'file_path', multi_select: false, options: ['file_path'], type: 'object' }] },
      askSchema,
    ),
    {
      questions: [{ header: 'Which file?', question: 'Which file?', multi_select: false, options: [{ label: 'file_path' }] }],
    },
  )
})
