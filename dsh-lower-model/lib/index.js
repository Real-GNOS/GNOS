/**
 * `dsh-lower-model` — make 0.5B-6B models behave like a careful agent.
 *
 * The plugin does three things only when the selected model is small:
 *
 * 1. Replaces the deployment's long system prompt with a compact, imperative
 *    manual (`agent.ctx` prompt section that shadows every inherited section).
 * 2. Cuts the model's tool catalog down to a short priority list, so tool
 *    selection is a small decision instead of a 30-way choice.
 * 3. Appends one structured task card to the first step of every turn, which
 *    frames the request without rewriting it, so the original text survives.
 *
 * Everything is registered on the Agent's own context, so it disappears when
 * the Agent is disposed or when the model selection stops naming a small model.
 *
 * @module dsh-lower-model
 */

import { randomUUID } from 'node:crypto'
import { Config, normalizeConfig } from './config.js'
import {
  compilePatterns,
  detectLanguage,
  normalizeRescuedArguments,
  parseTextToolCall,
  renderManual,
  renderTaskCard,
} from './prompt.js'

export { Config }

/** Services this plugin cannot work without. */
export const inject = ['agents', 'systemPrompt', 'tools']

/** Name of the compact manual section; also its shadow identity. */
const MANUAL_SECTION = 'lower-model:manual'
/** Source kind and section name of the injected task card. */
const CARD_KIND = 'lower-model'
const CARD_SECTION = 'lower-model:task-card'

/**
 * Register the plugin.
 * @param {import('@deepseek-ai/cordis').Context} ctx - the plugin's Loader context.
 * @param {unknown} rawConfig - the Loader row's `config`.
 */
export function apply(ctx, rawConfig) {
  const config = normalizeConfig(rawConfig)
  if (!config.enabled) return

  const includes = compilePatterns(config.models)
  const excludes = compilePatterns(config.excludeModels)
  /** @type {Map<object, { fiber: any, provider: string, model: string }>} */
  const armed = new Map()
  /** @type {Map<object, Promise<void>>} */
  const queues = new Map()

  const warn = (message) => {
    try {
      ctx.logger?.warn?.(`dsh-lower-model: ${message}`)
    } catch {
      // A failed log must never change behavior.
    }
  }

  /** Whether one captured selection should get the small-model treatment. */
  const wants = (selection) => {
    if (selection === undefined || selection === null) return false
    const model = typeof selection.model === 'string' ? selection.model : ''
    if (model.length === 0) return false
    const label = `${selection.provider ?? ''}/${model}`
    if (excludes.some((pattern) => pattern.test(model) || pattern.test(label))) return false
    if (config.activation === 'always') return true
    return includes.some((pattern) => pattern.test(model) || pattern.test(label))
  }

  /** Compute the visible-tool restriction for one small-model Agent. */
  const restriction = (agent) => {
    // The Agent-scoped view is what the model actually sees: it includes tools
    // inherited from the preset as well as global ones.
    const known = ctx.tools.definitions(agent).map((definition) => definition.name)
    const all = new Set(known)
    const blocked = new Set(config.blockedTools)

    if (config.maxTools === 0) {
      const deny = [...blocked].filter((name) => name !== 'run_code' && all.has(name))
      return deny.length > 0 ? { deny } : undefined
    }

    const ordered = []
    for (const name of [...config.extraTools, ...config.toolPriority]) {
      if (name === 'run_code' || blocked.has(name) || !all.has(name) || ordered.includes(name)) continue
      ordered.push(name)
    }
    if (ordered.length === 0) return undefined
    const allowed = ordered.slice(0, config.maxTools)
    const unrestrained = known.filter((name) => name !== 'run_code' && !blocked.has(name))
    if (allowed.length >= unrestrained.length) return undefined
    return { allow: allowed }
  }

  /** Render the manual for one assembly, using the step's admitted tool set when present. */
  const manualText = (agent, context) => {
    if (config.manual.trim().length > 0) return config.manual.trim()
    const tools = ctx.tools.definitions(agent, context?.toolSet)
    return renderManual({
      language: config.manualLanguage,
      tools,
      extraInstructions: config.extraInstructions,
    })
  }

  /** Install the compact prompt and the tool diet for one Agent. */
  const arm = async (agent, selection) => {
    let shadow = []
    if (config.promptMode === 'replace') {
      try {
        const assembly = await ctx.systemPrompt.assemble({
          agent,
          scope: agent,
          modelSelection: selection,
        })
        shadow = assembly.sections
          .map((section) => section.name)
          .filter((name) => name !== MANUAL_SECTION)
      } catch (error) {
        warn(`could not read the current system prompt, appending instead: ${errorMessage(error)}`)
      }
    }

    const diet = restriction(agent)
    let fiber
    try {
      fiber = agent.ctx.inject(['systemPrompt', 'tools'], (scope) => {
        scope.systemPrompt.section({
          name: MANUAL_SECTION,
          order: 0,
          text: (context) => manualText(agent, context),
        })
        for (const name of shadow) {
          try {
            // An empty section is dropped at render time, so this removes inherited
            // prose without touching the plugins that own it. A section already
            // registered on this Agent's own layer (for example
            // `context:file-reference`) cannot be shadowed from the same layer;
            // keep going so the manual and the tool diet still apply.
            scope.systemPrompt.section({ name, order: 1, text: '' })
          } catch {
            // Owned by the Agent layer; its (short) text stays.
          }
        }
        if (diet !== undefined) {
          try {
            scope.tools.restrict(diet)
          } catch (error) {
            // A tool registered on this Agent's own layer is not restrictable;
            // keep the compact prompt instead of failing the whole install.
            warn(`could not trim the tool set: ${errorMessage(error)}`)
          }
        }
      })
      await fiber
    } catch (error) {
      warn(`could not install the small-model prompt for ${String(agent.id)}: ${errorMessage(error)}`)
      try {
        await fiber?.dispose()
      } catch {
        // Already settled.
      }
      return
    }

    armed.set(agent, {
      fiber,
      provider: selection.provider,
      model: selection.model,
    })
  }

  /** Remove the small-model prompt and tool diet from one Agent. */
  const disarm = async (agent) => {
    const current = armed.get(agent)
    if (current === undefined) return
    armed.delete(agent)
    try {
      await current.fiber.dispose()
    } catch (error) {
      warn(`could not remove the small-model prompt: ${errorMessage(error)}`)
    }
  }

  /** Bring one Agent in line with its current model selection. */
  const sync = async (agent) => {
    const selection = agent.model.current()
    if (!wants(selection)) {
      await disarm(agent)
      return
    }
    const current = armed.get(agent)
    if (current !== undefined && current.provider === selection.provider && current.model === selection.model) return
    if (current !== undefined) await disarm(agent)
    await arm(agent, selection)
  }

  /** Serialize per-Agent syncs so model switches cannot interleave registrations. */
  const schedule = (agent) => {
    const tail = queues.get(agent) ?? Promise.resolve()
    const run = tail.catch(() => {}).then(() => sync(agent))
    queues.set(agent, run)
    run
      .finally(() => {
        if (queues.get(agent) === run) queues.delete(agent)
      })
      .catch(() => {})
    return run
  }

  // Existing agents first: this also covers a plugin reload in a live profile.
  for (const agent of ctx.agents.list()) void schedule(agent)

  ctx.on('agent/created', async ({ agent }) => {
    // Awaited: the first step must already see the compact prompt.
    await schedule(agent)
  })

  ctx.on('agent/disposed', ({ agent }) => {
    queues.delete(agent)
    void disarm(agent)
  })

  ctx.on('session/event', (session, event) => {
    // A model switch is durable; react before the next step is prepared.
    if (event.type !== 'model/selection') return
    const agent = ctx.agents.get(session.id)
    if (agent !== undefined) void schedule(agent)
  })

  // Some small models write the call as a text JSON envelope instead of using
  // the provider's tool-call channel. Convert that envelope into a real call so
  // the harness executes it; anything else passes through untouched.
  ctx.on('llm/stream', (options, next) => {
    const source = next()
    if (!config.rescueTextToolCalls) return source
    if (!wants({ provider: options?.provider, model: options?.model })) return source
    const tools = Array.isArray(options?.tools) ? options.tools : []
    if (tools.length === 0) return source
    return rescueTextToolCalls(source, tools)
  })

  ctx.on(
    'agent/pre-step',
    async ({ step, signal, modelSelection }, next) => {
      const decision = await next()
      if (decision.kind !== 'enter' || signal.aborted) return decision
      if (!config.taskCard || step !== 1) return decision
      if (!wants(modelSelection)) return decision

      const request = latestUserText(decision.messages)
      if (request === undefined) return decision

      const language =
        config.cardLanguage === 'auto' ? detectLanguage(request) : config.cardLanguage
      const card = renderTaskCard({
        language,
        request,
        maxFiles: config.maxCardFiles,
        maxRequestChars: config.maxCardRequestChars,
      })
      return { ...decision, messages: [...decision.messages, createCardMessage(card)] }
    },
    { prepend: true },
  )

  ctx.effect(
    () => async () => {
      queues.clear()
      const entries = [...armed.values()]
      armed.clear()
      for (const entry of entries) {
        try {
          await entry.fiber.dispose()
        } catch {
          // The Agent context may already be gone.
        }
      }
    },
    'dsh-lower-model:release',
  )
}

/**
 * Replace a text-form tool call with the provider's native chunk sequence.
 *
 * The whole response is buffered because the decision needs the complete text.
 * Small-model replies are short, and this only runs on small-model routes that
 * actually offered tools.
 */
async function* rescueTextToolCalls(pending, tools) {
  const source = await pending
  if (
    source === null ||
    source === undefined ||
    (typeof source[Symbol.asyncIterator] !== 'function' && typeof source[Symbol.iterator] !== 'function')
  ) {
    throw new TypeError('dsh-lower-model: llm/stream produced no iterable')
  }

  const buffered = []
  const text = []
  for await (const chunk of source) {
    buffered.push(chunk)
    if (chunk?.type === 'text-delta' && typeof chunk.text === 'string') text.push(chunk.text)
  }

  const call = parseTextToolCall(text.join(''), tools)
  if (call === undefined) {
    for (const chunk of buffered) yield chunk
    return
  }

  const schema = tools.find((tool) => tool?.name === call.name)?.parameters
  const argumentsJson = JSON.stringify(normalizeRescuedArguments(call.name, JSON.parse(call.arguments), schema))
  const id = randomUUID()
  yield { type: 'block-start', index: 0, blockType: 'tool-call' }
  yield { type: 'tool-call-delta', index: 0, id, name: call.name, argumentsDelta: argumentsJson }
  yield {
    type: 'block-end',
    index: 0,
    block: { type: 'tool-call', id, name: call.name, arguments: argumentsJson },
  }
  const usage = buffered.find((chunk) => chunk?.type === 'usage')
  if (usage !== undefined) yield usage
  // The original replay metadata describes the text response we just replaced;
  // dropping it keeps a replay from re-sending a call the model never made.
  yield { type: 'finish', reason: { kind: 'tool-calls' } }
}

/** Text of the newest user-authored request in one prepared step batch. */
function latestUserText(messages) {
  for (let index = messages.length - 1; index >= 0; index -= 1) {
    const message = messages[index]
    if (message?.role !== 'user') continue
    // Only a human/task-authored message is a request; injected snapshots,
    // notices, and this plugin's own card are not.
    if (message.source?.kind !== 'user') continue
    const parts = []
    for (const block of message.content ?? []) {
      if (block?.type === 'text' && typeof block.text === 'string') parts.push(block.text)
    }
    const text = parts.join('\n').trim()
    if (text.length > 0) return text
  }
  return undefined
}

/**
 * Build the durable, model-facing task-card message.
 *
 * `form: 'snapshot'` makes the Conversation layer present it as the plugin's
 * context contribution instead of a second user bubble.
 */
function createCardMessage(text) {
  const sections = [{ name: CARD_SECTION, text }]
  return deepFreeze(
    structuredClone({
      id: randomUUID(),
      role: 'user',
      content: [{ type: 'text', text }],
      source: { kind: CARD_KIND, form: 'snapshot', sections },
    }),
  )
}

/** Deep-freeze a value in place. */
function deepFreeze(value) {
  if (value !== null && typeof value === 'object' && !Object.isFrozen(value)) {
    Object.freeze(value)
    for (const key of Object.keys(value)) deepFreeze(value[key])
  }
  return value
}

/** Readable message for arbitrary thrown values. */
function errorMessage(error) {
  return error instanceof Error ? error.message : String(error)
}
