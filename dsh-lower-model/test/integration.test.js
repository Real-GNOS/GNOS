import test from 'node:test'
import assert from 'node:assert/strict'
import { existsSync } from 'node:fs'
import { pathToFileURL } from 'node:url'

/**
 * Live-API smoke test against the installed Harness packages.
 *
 * It mounts the real SystemPrompt service and a stub tools/agents service,
 * then verifies the three behaviors the plugin promises: the compact manual
 * replaces inherited prose, the tool diet is applied, and the task card is
 * appended once per turn. Skipped when the Harness install is not present.
 */

const DSH_INSTALL =
  process.env.DSH_INSTALL ??
  '/home/yin/.config/nvm/versions/node/v24.22.1/lib/node_modules/@deepseek-ai/dsh'
const CORDIS = `${DSH_INSTALL}/node_modules/@deepseek-ai/cordis/lib/index.js`
const SYSTEM_PROMPT = `${DSH_INSTALL}/node_modules/@deepseek-ai/dsh-system-prompt/lib/index.js`
const SCOPE = `${DSH_INSTALL}/node_modules/@deepseek-ai/dsh-scope/lib/index.js`
const LLM = `${DSH_INSTALL}/node_modules/@deepseek-ai/dsh-llm/lib/index.js`

const available = [CORDIS, SYSTEM_PROMPT, SCOPE, LLM].every((file) => existsSync(file))
const skip = available ? false : `Harness packages not found at ${DSH_INSTALL}`

const load = async (file) => import(pathToFileURL(file).href)

const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms))

async function waitFor(check, timeoutMs = 2000) {
  const start = Date.now()
  while (Date.now() - start < timeoutMs) {
    if (await check()) return true
    await sleep(10)
  }
  return false
}

const TOOLS = [
  { name: 'bash', description: 'Execute a bash command.', parameters: { type: 'object', properties: { command: { type: 'string' } }, required: ['command'] } },
  { name: 'read', description: 'Read a text file.', parameters: { type: 'object', properties: { file_path: { type: 'string' } }, required: ['file_path'] } },
  { name: 'write', description: 'Write a text file.', parameters: { type: 'object', properties: { file_path: { type: 'string' }, content: { type: 'string' } }, required: ['file_path', 'content'] } },
  { name: 'edit', description: 'Edit a text file.', parameters: { type: 'object', properties: { file_path: { type: 'string' } }, required: ['file_path'] } },
  { name: 'glob', description: 'Find files.', parameters: { type: 'object', properties: { pattern: { type: 'string' } }, required: ['pattern'] } },
  { name: 'grep', description: 'Search contents.', parameters: { type: 'object', properties: { pattern: { type: 'string' } }, required: ['pattern'] } },
  { name: 'present', description: 'Present files.', parameters: { type: 'object', properties: {} } },
  { name: 'todo_write', description: 'Write todos.', parameters: { type: 'object', properties: { todos: { type: 'array' } }, required: ['todos'] } },
]

test('compacts the prompt, trims tools, and adds a task card', { skip }, async () => {
  const { Context } = await load(CORDIS)
  const { default: SystemPrompt, renderPrompt } = await load(SYSTEM_PROMPT)
  const { createScope } = await load(SCOPE)
  const { BlockAssembler } = await load(LLM)
  const plugin = await import(new URL('../lib/index.js', import.meta.url).href)

  const ctx = new Context()

  // ---- stub services -------------------------------------------------------
  const restrictions = []
  const fakeTools = {
    definitions: () => TOOLS,
    restrict(filter) {
      restrictions.push(filter)
      return () => {}
    },
  }

  // Start on a big model: the plugin must stay out of the way, then react to
  // the model switch exactly as the live profile does.
  let selection = { provider: 'deepseek-account', model: 'deepseek-flash' }
  const agent = {
    id: 'session-lm-test',
    model: { current: () => selection },
  }
  // The real Agent is its own scope key; mirror that so scoped registrations
  // and assembly resolve the same layer.
  const scoped = createScope(ctx, agent)
  agent.ctx = scoped.ctx
  const fakeAgents = {
    list: () => [agent],
    get: (id) => (id === agent.id ? agent : undefined),
  }

  ctx.reflect.provide('tools', fakeTools)
  ctx.reflect.provide('agents', fakeAgents)

  await ctx.plugin(SystemPrompt, {})

  // A decoy inherited section must be shadowed, not duplicated.
  ctx.systemPrompt.section({ name: 'legacy:rules', order: 42, text: 'A LONG LEGACY RULE THAT MUST DISAPPEAR.' })

  // A section owned by the Agent's own layer, like `context:file-reference`.
  // It cannot be shadowed from the same layer; the plugin must survive that.
  await scoped.ctx.inject(['systemPrompt'], (scope) => {
    scope.systemPrompt.section({ name: 'context:file-reference', order: 900, text: 'AGENT LAYER FILE REFERENCE' })
  })

  await ctx.plugin(plugin, { manualLanguage: 'en', maxTools: 4 })

  // ---- a big model is left alone ------------------------------------------
  const untouched = renderPrompt(await ctx.systemPrompt.assemble({ agent, scope: agent }))
  assert.ok(!untouched.includes('# SMALL MODEL MODE'))
  assert.match(untouched, /A LONG LEGACY RULE/)

  // ---- switching to a small model arms through session/event --------------
  selection = { provider: 'ollama', model: 'qwen2.5-coder:0.5b' }
  ctx.emit('session/event', { id: agent.id }, { type: 'model/selection' })
  const armed = await waitFor(async () => {
    const assembly = await ctx.systemPrompt.assemble({ agent, scope: agent })
    return assembly.sections.some((section) => section.name === 'lower-model:manual')
  })
  assert.equal(armed, true, 'the manual section was installed')

  const assembly = await ctx.systemPrompt.assemble({ agent, scope: agent })
  const prompt = renderPrompt(assembly)
  assert.match(prompt, /# SMALL MODEL MODE/)
  assert.match(prompt, /- bash\(command\)/)
  assert.ok(!prompt.includes('A LONG LEGACY RULE'), 'inherited section was shadowed')
  assert.ok(!prompt.includes('You are an AI agent powered by DeepSeek Harness.'), 'harness identity was shadowed')
  assert.match(prompt, /AGENT LAYER FILE REFERENCE/, 'Agent-layer sections cannot be shadowed and must stay')
  assert.match(prompt, /## HOW TO CALL A TOOL/)
  assert.match(prompt, /- run a shell command → bash \{"command": "ls -la"\}/)

  assert.equal(restrictions.length, 1)
  assert.deepEqual(restrictions[0], { allow: ['bash', 'read', 'write', 'edit'] })

  // ---- per-turn card -------------------------------------------------------
  const userMessage = {
    id: 'm1',
    role: 'user',
    source: { kind: 'user' },
    content: [{ type: 'text', text: '帮我修复 src/main.c 的编译错误' }],
  }
  const decision = await ctx.waterfall(
    ctx,
    'agent/pre-step',
    { agent, step: 1, turn: 1, signal: new AbortController().signal, modelSelection: selection, messages: [userMessage] },
    async () => ({ kind: 'enter', messages: [userMessage] }),
  )
  assert.equal(decision.kind, 'enter')
  assert.equal(decision.messages.length, 2)
  const card = decision.messages[1]
  assert.equal(card.source.kind, 'lower-model')
  assert.match(card.content[0].text, /^\[任务卡\]/)
  assert.match(card.content[0].text, /相关文件: src\/main\.c/)
  assert.ok(Object.isFrozen(card), 'the card is frozen before publication')

  // ---- text-form tool call rescue -----------------------------------------
  const collect = async (iterable) => {
    const chunks = []
    for await (const chunk of iterable) chunks.push(chunk)
    return chunks
  }
  const streamOptions = {
    provider: 'ollama',
    model: 'qwen2.5-coder:0.5b',
    tools: [
      {
        name: 'read',
        description: 'Read a file.',
        parameters: {
          type: 'object',
          properties: {
            file_path: { type: 'string' },
            offset: { type: 'integer', minimum: 1 },
            limit: { type: 'integer', minimum: 1 },
          },
          required: ['file_path'],
        },
      },
    ],
  }
  const asTextStream = (text) => async () =>
    (async function* () {
      yield { type: 'block-start', index: 0, blockType: 'text' }
      yield { type: 'text-delta', index: 0, text }
      yield { type: 'block-end', index: 0, block: { type: 'text', text } }
      yield { type: 'usage', usage: { inputTokens: 10, outputTokens: 5 } }
      yield { type: 'finish', reason: { kind: 'stop' } }
    })()

  const textCall = '```json\n{\n  "name": "read",\n  "arguments": {\n    "file_path": "/home/yin/GNOS",\n    "offset": 0,\n    "limit": 2000\n  }\n}\n```'
  const rescued = await collect(
    await ctx.waterfall(ctx, 'llm/stream', streamOptions, asTextStream(textCall)),
  )
  assert.deepEqual(
    rescued.map((chunk) => chunk.type),
    ['block-start', 'tool-call-delta', 'block-end', 'usage', 'finish'],
  )
  assert.equal(rescued[0].blockType, 'tool-call')
  assert.equal(rescued[1].name, 'read')
  assert.deepEqual(JSON.parse(rescued[1].argumentsDelta), { file_path: '/home/yin/GNOS', limit: 2000 })
  assert.equal(rescued[4].reason.kind, 'tool-calls')

  // The synthetic chunks must assemble into a real, executable tool call.
  const assembler = new BlockAssembler()
  for (const chunk of rescued) assembler.push(chunk)
  const blocks = assembler.blocks()
  assert.equal(blocks.length, 1)
  assert.equal(blocks[0].type, 'tool-call')
  assert.equal(blocks[0].name, 'read')
  assert.deepEqual(assembler.finish, { kind: 'tool-calls' })

  // Ordinary replies pass through unchanged.
  const plain = await collect(await ctx.waterfall(ctx, 'llm/stream', streamOptions, asTextStream('Hello there.')))
  assert.deepEqual(
    plain.map((chunk) => chunk.type),
    ['block-start', 'text-delta', 'block-end', 'usage', 'finish'],
  )
  assert.equal(plain[1].text, 'Hello there.')
  assert.equal(plain[4].reason.kind, 'stop')

  // An unknown tool name is model hallucination, not a call; leave it as text.
  const hallucinated = await collect(
    await ctx.waterfall(
      ctx,
      'llm/stream',
      streamOptions,
      asTextStream('{"name": "complete_request", "arguments": {"prompt": "..."}}'),
    ),
  )
  assert.equal(hallucinated[1].type, 'text-delta')

  // A call followed by invented fragments, in the exact shape observed live.
  const askOptions = {
    provider: 'ollama',
    model: 'qwen2.5-coder:0.5b',
    tools: [
      {
        name: 'ask_user_question',
        description: 'Ask the user.',
        parameters: {
          type: 'object',
          properties: { questions: { type: 'array', items: { type: 'object' } } },
          required: ['questions'],
        },
      },
    ],
  }
  const askText =
    '{"name": "ask_user_question", "arguments": {"questions":[{"header":"Which file is the text file you are trying to read?","id":"file_path","multi_select":false,"options":["file_path"],"type":"object"}]}}\n' +
    '{"response":"Please provide the file path of the text file you are trying to read."}\n' +
    '{"description":"Questions to ask the user before continuing."}'
  const askRescued = await collect(await ctx.waterfall(ctx, 'llm/stream', askOptions, asTextStream(askText)))
  assert.deepEqual(
    askRescued.map((chunk) => chunk.type),
    ['block-start', 'tool-call-delta', 'block-end', 'usage', 'finish'],
  )
  assert.equal(askRescued[1].name, 'ask_user_question')
  const askArgs = JSON.parse(askRescued[1].argumentsDelta)
  assert.equal(askArgs.questions[0].question, 'Which file is the text file you are trying to read?')
  assert.deepEqual(askArgs.questions[0].options, [{ label: 'file_path' }])
  assert.equal('id' in askArgs.questions[0], false)

  // ---- big-model switch disarms -------------------------------------------
  selection = { provider: 'deepseek-account', model: 'deepseek-flash' }
  ctx.emit('session/event', { id: agent.id }, { type: 'model/selection' })
  const disarmed = await waitFor(async () => {
    const next = await ctx.systemPrompt.assemble({ agent, scope: agent })
    return !next.sections.some((section) => section.name === 'lower-model:manual')
  })
  assert.equal(disarmed, true, 'the manual was removed after the model switch')

  const restored = renderPrompt(await ctx.systemPrompt.assemble({ agent, scope: agent }))
  assert.match(restored, /A LONG LEGACY RULE/, 'inherited prose is restored')

  await scoped.dispose()
})
