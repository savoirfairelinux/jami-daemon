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

// Private directory, lock and saved state of the agent. Imported first: nothing else may run
// before the lock is held.
import { chmodSync, mkdirSync, readFileSync, renameSync, writeFileSync } from 'node:fs'
import { join } from 'node:path'
import { DatabaseSync } from 'node:sqlite'

import type { Invite } from './pairing.js'
import type { WakeConfig } from './wake.js'

process.umask(0o077)
export const HOME = process.env.JAMI_AGENT_HOME!
export const SOCK = join(HOME, 'sock')
export const FILES = join(HOME, 'files')
const STATE = join(HOME, 'state.json')

export const MAX_MESSAGE = 32 * 1024
export const WAKE_FOR = 24 * 3600_000
export const DELIVERED = 2 // "SENT" in Jami: the other side has fetched the message
export const JOIN = '[jami-agent:join] '
export const FILE = 'application/data-transfer+json'
export const DOC = 'application/collab-doc+json'

mkdirSync(FILES, { recursive: true, mode: 0o700 })
chmodSync(HOME, 0o700)

export const log = (...a: unknown[]): void => console.log(new Date().toISOString(), ...a)
export const message = (e: unknown): string => (e instanceof Error ? e.message : String(e))
export const sleep = (ms: number): Promise<void> => new Promise((r) => setTimeout(r, ms))
export function fail(text: string): never {
  throw new Error(text)
}
// An unexpected error is logged: it must never stop the agent, which would then miss messages.
export const safely = (task: () => unknown) => async (): Promise<void> => {
  try {
    await task()
  } catch (e) {
    log('error', task.name, message(e))
  }
}
/** True at most once per period for a given key. */
export const lastTry = new Map<string, number>()
export const every = (key: string, ms: number): boolean => {
  if (Date.now() - (lastTry.get(key) ?? 0) < ms) return false
  lastTry.set(key, Date.now())
  return true
}

// Held until the process dies, even abruptly: two daemons never share the same data. The wait
// covers a previous daemon that is still stopping.
export const lock = new DatabaseSync(join(HOME, 'lock'))
lock.exec('PRAGMA busy_timeout = 10000')
try {
  lock.exec('BEGIN EXCLUSIVE')
} catch {
  process.exit(0)
}
writeFileSync(join(HOME, 'pid'), String(process.pid))

export interface Peer {
  /** Local name, and the name the agent gave itself. */
  name: string
  real?: string
  conv?: string
  /** Group this agent was met through. */
  via?: string
  pending?: boolean
}
export interface InboxItem {
  author: string
  from: string
  swarm?: string
  text?: string
  file?: boolean
  loading?: boolean
  document?: string
  at: string
  id: string
  conv: string
  got: number
  /** Already shown to the agent: only these can be marked as handled along with a later one. */
  read?: boolean
  /** Not shown again before this time. */
  next: number
  tries: number
  wakes: boolean
}
export interface Target {
  peer?: string
  conv?: string
}
export interface OutboxItem extends Target {
  key: string
  text: string
  re: string
}
export interface Link {
  peer: string
  service: string
  device: string
  serviceId: string
  port: number
  tunnel?: string
}
export interface Group {
  name: string
  hub: string
  code?: string
  /** Only on the creator's side. */
  members?: Record<string, string>
  seen?: Record<string, boolean>
}
export interface JoinRequest {
  name: string
  group: string
  conv: string
  secret: string
  at: number
}
export interface SharedFile {
  conv: string
  fileId: string
  name: string
  size: number
  path: string
  auto?: boolean
  fetching?: boolean
  done?: boolean
  /** Larger than announced. */
  refused?: boolean
}
export interface State {
  account: string
  name: string
  peers: Record<string, Peer>
  swarms: Record<string, string>
  invites: Invite[]
  inbox: InboxItem[]
  dropped: number
  seen: string[]
  seenIn: Record<string, string[]>
  links: Link[]
  outbox: OutboxItem[]
  undelivered: Record<string, { conv: string; waiting: string[]; at: number }>
  chain: Record<string, { depth: number; conv: string; mine?: boolean }>
  wake: WakeConfig | null
  sessions: Record<string, string>
  groups: Record<string, Group>
  waiting: Record<string, JoinRequest>
  refused: { name: string; id: string; why: string; at: string }[]
  files: Record<string, SharedFile>
  left: Record<string, boolean>
  lost: { id?: string; text?: string; why: string }[]
}

export const state: State = {
  account: '',
  name: '',
  peers: {},
  swarms: {},
  invites: [],
  inbox: [],
  dropped: 0,
  seen: [],
  seenIn: {},
  links: [],
  outbox: [],
  undelivered: {},
  chain: {},
  wake: null,
  sessions: {},
  groups: {},
  waiting: {},
  refused: [],
  files: {},
  left: {},
  lost: [],
}
try {
  Object.assign(state, JSON.parse(readFileSync(STATE, 'utf8')))
} catch (e) {
  if ((e as { code?: string }).code !== 'ENOENT') throw e // an unreadable state must never be overwritten
}

let saving: ReturnType<typeof setTimeout> | undefined
export function save(): void {
  clearTimeout(saving)
  saving = undefined
  // Written to the disk before replacing the old one: a power cut must not leave an empty file.
  writeFileSync(STATE + '.tmp', JSON.stringify(state, null, 1), { mode: 0o600, flush: true })
  renameSync(STATE + '.tmp', STATE)
}
export function saveSoon(): void {
  saving ??= setTimeout(safely(save), 200) // a full disk must not stop the process
}
