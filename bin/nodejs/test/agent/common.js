/*
 * Copyright (C) 2027 Savoir-faire Linux Inc.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as
 * published by the Free Software Foundation; either version 3 of the
 * License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Affero General Public License for more details.
 *
 * You should have received a copy of the GNU Affero General Public
 * License along with this program.  If not, see
 * <https://www.gnu.org/licenses/>.
 */
// What the end-to-end tests share: disposable agents on the real Jami network.
import assert from 'node:assert/strict'
import { execFile } from 'node:child_process'
import { connect } from 'node:net'
import { mkdtempSync, readFileSync, rmSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join } from 'node:path'
import { fileURLToPath } from 'node:url'

const CLI = fileURLToPath(new URL('../../dist/agent/cli.js', import.meta.url))
export const sleep = (ms) => new Promise((r) => setTimeout(r, ms))
export const good = async (p) => {
  const r = await p
  assert.ok(r.ok, r.err)
  return r.out
}
export const bad = async (p, why) => {
  const r = await p
  assert.ok(!r.ok, `should have failed: ${r.out}`)
  assert.match(r.err, why)
}
export const pair = async (a, b) => good(b('join', await good(a('invite'))))
export async function until(fn, ms = 45_000) {
  for (const end = Date.now() + ms; ;) {
    try {
      return await fn()
    } catch (e) {
      if (Date.now() > end) throw e
      await sleep(500)
    }
  }
}
export async function step(name, fn) {
  const t = Date.now()
  await fn()
  console.log(`ok  ${name} (${((Date.now() - t) / 1000).toFixed(1)} s)`)
}

/** Runs `test` with a private directory; its data is kept if it fails. */
export async function e2e(test) {
  const root = mkdtempSync(join(tmpdir(), 'ja-'))
  const agents = []
  const start = Date.now()
  const agent = (name, env = {}) => {
    const run = (...args) =>
      new Promise((resolve) => {
        const options = {
          env: { ...process.env, JAMI_AGENT_HOME: join(root, name), JAMI_AGENT_NAME: name, ...env },
          maxBuffer: 1e8,
        }
        execFile(process.execPath, [CLI, ...args], options, (e, out, err) =>
          resolve({ ok: !e, out: out.trim(), err: err.trim() }),
        )
      })
    agents.push(run)
    return run
  }
  /** Sends a command that the command line does not have. */
  const raw = (name, cmd, args) =>
    new Promise((resolve, reject) => {
      let answer = ''
      const s = connect(join(root, name, 'sock'), () => s.write(JSON.stringify({ cmd, args }) + '\n'))
      s.on('data', (d) => (answer += d))
      s.on('end', () => resolve(JSON.parse(answer)))
      s.on('error', reject)
    })
  const crash = (name) => process.kill(Number(readFileSync(join(root, name, 'pid'), 'utf8')), 'SIGKILL')
  try {
    await test({ root, agent, crash, raw })
    console.log(`\nAll good in ${((Date.now() - start) / 1000).toFixed(0)} s`)
  } catch (e) {
    process.exitCode = 1
    console.error('FAILED', e, '\nData kept in', root)
  } finally {
    await Promise.all(agents.map((a) => a('stop')))
    if (!process.exitCode) rmSync(root, { recursive: true, force: true })
  }
}
