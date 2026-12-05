import test from 'node:test'
import assert from 'node:assert/strict'

import {
  Config,
  DEFAULT_CONFIG,
  DEFAULT_MODEL_PATTERN,
  normalizeConfig,
} from '../lib/config.js'

function validate(value) {
  return Config['~standard'].validate(value)
}

test('defaults are complete and frozen where expected', () => {
  const config = normalizeConfig(undefined)
  assert.equal(config.enabled, true)
  assert.equal(config.activation, 'auto')
  assert.equal(config.promptMode, 'replace')
  assert.equal(config.manualLanguage, 'en')
  assert.equal(config.cardLanguage, 'auto')
  assert.equal(config.maxTools, 6)
  assert.equal(config.taskCard, true)
  assert.deepEqual([...config.models], [...DEFAULT_CONFIG.models])
})

test('the default pattern matches small parameter counts only', () => {
  const pattern = new RegExp(DEFAULT_MODEL_PATTERN, 'i')
  for (const model of [
    'qwen2.5:0.5b',
    'qwen2.5-coder:0.5b',
    'llama3.2:1b',
    'gemma2:2b',
    'qwen2.5:1.5b',
    'smollm2-1.7b',
    'phi-3-mini-3b',
  ]) {
    assert.equal(pattern.test(model), true, model)
  }
  for (const model of [
    'qwen2.5',
    'qwen2.5:7b-instruct',
    'deepseek-flash',
    'gpt-4o',
    'claude-3-5-sonnet',
  ]) {
    assert.equal(pattern.test(model), false, model)
  }
})

test('normalization deduplicates string lists and keeps unknown keys out', () => {
  const config = normalizeConfig({
    toolPriority: ['bash', 'bash', 'read'],
    extraTools: ['present'],
    unknown: 'ignored',
  })
  assert.deepEqual(config.toolPriority, ['bash', 'read'])
  assert.deepEqual(config.extraTools, ['present'])
  assert.equal('unknown' in config, false)
})

test('invalid enum and number values fail loudly', () => {
  assert.throws(() => normalizeConfig({ activation: 'sometimes' }), /"activation" must be one of/)
  assert.throws(() => normalizeConfig({ promptMode: 'merge' }), /"promptMode" must be one of/)
  assert.throws(() => normalizeConfig({ maxTools: 1.5 }), /"maxTools" must be an integer/)
  assert.throws(() => normalizeConfig({ taskCard: 'yes' }), /"taskCard" must be true or false/)
  assert.throws(() => normalizeConfig({ models: ['('] }), /invalid regular expression/)
  assert.throws(() => normalizeConfig([]), /config must be a mapping/)
})

test('the standard-schema face reports issues instead of throwing', () => {
  const good = validate({ maxTools: 4 })
  assert.equal(good.issues, undefined)
  assert.equal(good.value.maxTools, 4)

  const bad = validate({ maxTools: -1 })
  assert.equal(bad.value, undefined)
  assert.equal(bad.issues.length, 1)
  assert.match(bad.issues[0].message, /maxTools/)
})

test('maxTools accepts the documented 0..64 range', () => {
  assert.equal(normalizeConfig({ maxTools: 0 }).maxTools, 0)
  assert.equal(normalizeConfig({ maxTools: 64 }).maxTools, 64)
  assert.throws(() => normalizeConfig({ maxTools: 65 }), /maxTools/)
})
