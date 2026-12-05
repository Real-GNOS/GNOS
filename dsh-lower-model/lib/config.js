/**
 * Configuration for `dsh-lower-model`.
 *
 * The plugin ships no runtime dependencies, so it exports a Standard Schema
 * (`~standard.validate`) instead of a Schemastery schema. Cordis validates the
 * Loader row's `config` with it before activation; invalid values fail loudly
 * with a readable message instead of being silently ignored.
 *
 * @module dsh-lower-model/config
 */

/**
 * Default model-size matcher.
 *
 * Matches a parameter count immediately followed by `b`, so `qwen2.5:0.5b`,
 * `llama3.2:1b`, `gemma2:2b` and `qwen2.5-coder:1.5b` match while the version
 * number inside `qwen2.5` does not. The lookarounds keep `2` from matching in
 * `qwen2.5`, and keep `1b` from matching inside a longer token.
 */
export const DEFAULT_MODEL_PATTERN =
  String.raw`(?<![0-9.])(?:0\.5|0\.6|0\.75|1|1\.1|1\.5|1\.7|2|2\.7|3|3\.8|4|5|6)b(?![a-z0-9])`

/**
 * Tool preference order. The first `maxTools` entries that are actually
 * registered stay visible; everything else is hidden for the small model.
 * `bash` leads because a shell covers most file and build work even when the
 * model has never learned a dedicated tool.
 */
export const DEFAULT_TOOL_PRIORITY = Object.freeze([
  'bash',
  'read',
  'write',
  'edit',
  'ask_user_question',
  'glob',
  'grep',
  'working_directory',
  'read_image',
  'present',
  'todo_write',
])

/** Fields the Loader row may set, with their defaults. */
export const DEFAULT_CONFIG = Object.freeze({
  enabled: true,
  activation: 'auto',
  models: Object.freeze([DEFAULT_MODEL_PATTERN]),
  excludeModels: Object.freeze([]),
  promptMode: 'replace',
  manualLanguage: 'en',
  cardLanguage: 'auto',
  manual: '',
  extraInstructions: '',
  maxTools: 6,
  toolPriority: DEFAULT_TOOL_PRIORITY,
  extraTools: Object.freeze([]),
  blockedTools: Object.freeze([]),
  taskCard: true,
  rescueTextToolCalls: true,
  maxCardFiles: 4,
  maxCardRequestChars: 4000,
})

const ACTIVATIONS = new Set(['auto', 'always'])
const PROMPT_MODES = new Set(['replace', 'append'])
const LANGUAGES = new Set(['en', 'zh'])
const CARD_LANGUAGES = new Set(['auto', 'en', 'zh'])

function fail(message) {
  throw new TypeError(`dsh-lower-model config: ${message}`)
}

function boolean(value, fallback, field) {
  if (value === undefined) return fallback
  if (typeof value !== 'boolean') fail(`"${field}" must be true or false`)
  return value
}

function enumerated(value, fallback, field, allowed) {
  if (value === undefined) return fallback
  if (typeof value !== 'string' || !allowed.has(value)) {
    fail(`"${field}" must be one of ${[...allowed].map((v) => JSON.stringify(v)).join(', ')}`)
  }
  return value
}

function string(value, fallback, field) {
  if (value === undefined) return fallback
  if (typeof value !== 'string') fail(`"${field}" must be a string`)
  return value
}

function integer(value, fallback, field, min, max) {
  if (value === undefined) return fallback
  if (!Number.isInteger(value) || value < min || value > max) {
    fail(`"${field}" must be an integer from ${min} to ${max}`)
  }
  return value
}

function strings(value, fallback, field) {
  if (value === undefined) return fallback
  if (!Array.isArray(value)) fail(`"${field}" must be an array of strings`)
  const result = []
  for (const entry of value) {
    if (typeof entry !== 'string' || entry.length === 0) fail(`"${field}" entries must be non-empty strings`)
    if (!result.includes(entry)) result.push(entry)
  }
  return result
}

function patterns(value, fallback, field) {
  const list = strings(value, fallback, field)
  for (const source of list) {
    try {
      // Compile once here so a typo fails at activation with the field named.
      new RegExp(source, 'i')
    } catch (error) {
      fail(`"${field}" has an invalid regular expression ${JSON.stringify(source)}: ${error.message}`)
    }
  }
  return list
}

/**
 * Validate and normalize one Loader row config.
 * @param {unknown} raw - `config` from `cordis.patch.yml`, or anything else.
 * @returns {typeof DEFAULT_CONFIG} a complete, validated config object.
 */
export function normalizeConfig(raw) {
  if (raw === undefined || raw === null) return { ...DEFAULT_CONFIG }
  if (typeof raw !== 'object' || Array.isArray(raw)) fail('config must be a mapping')

  return {
    enabled: boolean(raw.enabled, DEFAULT_CONFIG.enabled, 'enabled'),
    activation: enumerated(raw.activation, DEFAULT_CONFIG.activation, 'activation', ACTIVATIONS),
    models: patterns(raw.models, [...DEFAULT_CONFIG.models], 'models'),
    excludeModels: patterns(raw.excludeModels, [...DEFAULT_CONFIG.excludeModels], 'excludeModels'),
    promptMode: enumerated(raw.promptMode, DEFAULT_CONFIG.promptMode, 'promptMode', PROMPT_MODES),
    manualLanguage: enumerated(raw.manualLanguage, DEFAULT_CONFIG.manualLanguage, 'manualLanguage', LANGUAGES),
    cardLanguage: enumerated(raw.cardLanguage, DEFAULT_CONFIG.cardLanguage, 'cardLanguage', CARD_LANGUAGES),
    manual: string(raw.manual, DEFAULT_CONFIG.manual, 'manual'),
    extraInstructions: string(raw.extraInstructions, DEFAULT_CONFIG.extraInstructions, 'extraInstructions'),
    maxTools: integer(raw.maxTools, DEFAULT_CONFIG.maxTools, 'maxTools', 0, 64),
    toolPriority: strings(raw.toolPriority, [...DEFAULT_CONFIG.toolPriority], 'toolPriority'),
    extraTools: strings(raw.extraTools, [...DEFAULT_CONFIG.extraTools], 'extraTools'),
    blockedTools: strings(raw.blockedTools, [...DEFAULT_CONFIG.blockedTools], 'blockedTools'),
    taskCard: boolean(raw.taskCard, DEFAULT_CONFIG.taskCard, 'taskCard'),
    rescueTextToolCalls: boolean(raw.rescueTextToolCalls, DEFAULT_CONFIG.rescueTextToolCalls, 'rescueTextToolCalls'),
    maxCardFiles: integer(raw.maxCardFiles, DEFAULT_CONFIG.maxCardFiles, 'maxCardFiles', 0, 12),
    maxCardRequestChars: integer(
      raw.maxCardRequestChars,
      DEFAULT_CONFIG.maxCardRequestChars,
      'maxCardRequestChars',
      200,
      100000,
    ),
  }
}

/** Standard Schema face consumed by Cordis `resolveConfig`. */
export const Config = Object.freeze({
  '~standard': Object.freeze({
    version: 1,
    vendor: 'dsh-lower-model',
    validate(value) {
      try {
        return { value: normalizeConfig(value) }
      } catch (error) {
        return { issues: [{ message: error instanceof Error ? error.message : String(error) }] }
      }
    },
  }),
})
