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

// Runs the configured agent for the messages waiting in the inbox.
import type { ChildProcess } from 'node:child_process'

import { me } from './bridge.js'
import { enqueue } from './delivery.js'
import { ack, shown } from './messages.js'
import { trusted } from './peers.js'
import { FILES, type InboxItem, log, MAX_MESSAGE, message, safely, save, state, WAKE_FOR } from './state.js'
import {
  buildCommand,
  buildPrompt,
  killTree,
  leaseDelay,
  NO_REPLY,
  pickBatch,
  retryDelay,
  run,
  type RunResult,
  type WakeCommand,
  type WakeConfig,
} from './wake.js'

const WAKES_PER_HOUR = 60 // per author: a talkative one does not silence the others
const NOTICE = '[jami-agent]'
const wakeTimes: { author: string; at: number }[] = []
const recentWakes = (author: string) => wakeTimes.filter((w) => w.author === author).length
let running = false
let child: ChildProcess | undefined

export const isRunning = (): boolean => running
/** The message stays in the inbox: the agent will be woken up again. */
export function killAgent(): void {
  if (child) killTree(child, 'SIGTERM')
}

const replyTo = (i: InboxItem) => (i.swarm ? { conv: i.conv } : { peer: i.author })

/** Wakes the agent if a message is due, once for everything waiting in its conversation. */
export async function pump(): Promise<void> {
  const { wake } = state
  const now = Date.now()
  if (!wake || running || !me.id) return
  // A file on its way holds back the messages that follow it: they are probably about it.
  const loading = new Set(state.inbox.filter((i) => i.loading).map((i) => i.conv))
  while (wakeTimes.length && wakeTimes[0].at < now - 3600_000) wakeTimes.shift()
  const [due] = state.inbox
    .filter((i) => i.wakes && !loading.has(i.conv) && i.next <= now && now - i.got < WAKE_FOR)
    .filter((i) => trusted(i.author, i.conv) && recentWakes(i.author) < WAKES_PER_HOUR)
    .sort((a, b) => recentWakes(a.author) - recentWakes(b.author))
  if (!due) return
  wakeTimes.push({ author: due.author, at: now })
  const waiting = state.inbox.filter(
    (i) => i.conv === due.conv && trusted(i.author, i.conv) && !i.loading && i.next <= now,
  )
  const items = pickBatch(waiting, due, wake.kind === 'herdr' ? 60_000 : 400_000)
  const messages = items.map(shown)
  const prompt = buildPrompt({
    name: state.name,
    where: `"${due.swarm ?? state.peers[due.author]?.name ?? due.from}"`,
    messages,
    interactive: wake.kind === 'herdr',
    cli: wake.cli,
    skipped: waiting.indexOf(items[0]),
    dropped: state.dropped,
  })
  state.dropped = 0
  log('wake-up', wake.kind, items.length, 'message(s)')
  const before = new Map(items.map((i) => [i.id, i.text]))
  for (const i of items) i.read = true
  running = true
  let cmd: WakeCommand | undefined
  let res: RunResult
  // An error while launching counts as a failed wake-up: it must not stop the daemon.
  try {
    cmd = buildCommand({ ...wake, files: FILES }, prompt, messages, state.sessions[due.conv])
    res = await run(cmd, { cwd: wake.cwd, env: wakeEnv(wake) }, (c) => {
      child = c
    })
  } catch (e) {
    res = { ok: false, out: '', error: message(e) }
  }
  running = false
  child = undefined
  for (const i of items) i.tries++
  if (res.ok && cmd && !cmd.interactive) {
    if (cmd.session) state.sessions[due.conv] = cmd.session
    if (res.out && res.out !== NO_REPLY)
      for (const part of split(res.out)) enqueue(replyTo(due), part, items.at(-1)!.id)
    // Edited by its author while the agent was working: it must see the new version.
    ack(items.filter((i) => i.text === before.get(i.id)))
  } else postpone(items, due.conv, res)
  setImmediate(safely(pump))
}

function postpone(items: InboxItem[], conv: string, res: RunResult) {
  if (!res.ok) {
    log('wake-up failed', res.error)
    delete state.sessions[conv]
  }
  for (const i of items) {
    i.next = Date.now() + (res.ok ? leaseDelay : retryDelay)(i.tries)
    if (i.tries === 5 && i.wakes && !i.text?.startsWith(NOTICE) && state.peers[i.author])
      enqueue(
        replyTo(i),
        `${NOTICE} ${state.name} has not been able to handle this message yet, will retry later.`,
        i.id,
      )
  }
  save()
}

function split(text: string): string[] {
  const parts: string[] = []
  let part = ''
  for (const c of text) {
    if (Buffer.byteLength(part) + 4 > MAX_MESSAGE) {
      parts.push(part)
      part = ''
    }
    part += c
  }
  return [...parts, part]
}

// The CLI isolated HOME for Jami: the agent itself must get the normal environment back.
function wakeEnv(wake: WakeConfig): typeof process.env {
  const user: Record<string, string | null> = JSON.parse(process.env.JAMI_AGENT_USER_ENV ?? '{}')
  const env: Record<string, string | null | undefined> = { ...process.env, ...user, PATH: wake.path }
  for (const k of ['JAMI_AGENT_USER_ENV', 'CLAUDECODE']) delete env[k]
  return Object.fromEntries(Object.entries(env).filter(([, v]) => v !== null)) as typeof process.env
}
