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

// Receiving: what enters the inbox, and how it is shown.
import { me, type SwarmMessage } from './bridge.js'
import { confirmSent, delivered, track } from './delivery.js'
import { addFile, autoFetch, keepFetching, safeName } from './files.js'
import { joinGroup } from './groups.js'
import { checkRequest } from './pairing.js'
import { nameOf, peerConv, roster, swarms, trusted } from './peers.js'
import { DELIVERED, DOC, FILE, type InboxItem, JOIN, log, MAX_MESSAGE, safely, save, saveSoon, state } from './state.js'
import type { ShownMessage } from './wake.js'
import { pump } from './wakeup.js'

const MAX_UNREAD_BYTES = 1024 * 1024 // per author: nobody can push out the messages of the others
const MAX_CHAIN = 20 // replies to replies before no longer waking anybody: breaks loops

let readers: (() => void)[] = []
/** Called once when something may have become readable. */
export const onReadable = (reader: () => void): number => readers.push(reader)
export function wakeReaders(): void {
  const woken = readers
  readers = []
  for (const reader of woken) reader()
}

// Per conversation: otherwise a talkative group would make old orders from another one be
// forgotten, then replayed.
function markSeen(conv: string, id: string) {
  state.seenIn[conv] = [...(state.seenIn[conv] ?? []), id].slice(-300)
}

// In a group, waking everybody at each message would make the number of replies explode: one has to
// be named (@name, @all) or be replied to, except with --all.
function wakes(text: string, conv: string, swarm: boolean, repliesToMe: boolean, depth: number): boolean {
  if (depth >= MAX_CHAIN) {
    log('chain of replies too long, no wake-up')
    return false
  }
  if (!swarm || state.wake?.all || repliesToMe) return true
  const names = [...text.matchAll(/@([A-Za-z0-9_-]+)/g)].map((m) => m[1].toLowerCase())
  return ['all', state.name, roster(conv)[me.id]].some((n) => !!n && names.includes(n.toLowerCase()))
}

function isContent(m: SwarmMessage): boolean {
  if (m.type === FILE) return !!m.body.fileId
  if (m.type === DOC) return !!m.body.displayName
  return m.type === 'text/plain' && !!m.body.body
}

export function receive(conv: string, m: SwarmMessage): void {
  const from = m.body?.author
  const text = m.body?.body
  if (from === me.id)
    for (const [peer, status] of Object.entries(m.status ?? {})) if (status >= DELIVERED) delivered(m.id, peer)
  if (!from || state.seen.includes(m.id) || state.seenIn[conv]?.includes(m.id) || !isContent(m)) return
  // An already paired agent entering a group: the private conversation guarantees who is asking.
  if (text?.startsWith(JOIN) && conv === peerConv(from)) {
    markSeen(conv, m.id)
    const ok = checkRequest(Buffer.from(text.slice(JOIN.length)), from, me.id, state.invites)
    if (ok?.invite.group) joinGroup(ok, from, '')
    return saveSoon()
  }
  const re = m.body['reply-to']
  const parent = Object.hasOwn(state.chain, re) ? state.chain[re] : undefined
  const depth = parent ? parent.depth + 1 : 0
  const link = () => {
    state.chain[m.id] = { depth, conv, ...(from === me.id && { mine: true }) }
    const ids = Object.keys(state.chain)
    if (ids.length > 3000) for (const id of ids.slice(0, 1000)) delete state.chain[id]
    markSeen(conv, m.id)
  }
  if (from === me.id) {
    link()
    track(conv, m)
    if (m.type === 'text/plain') confirmSent(conv, m)
    return saveSoon()
  }
  const swarm = swarms().find((s) => s.id === conv)
  const wanted = wakes(text ?? '', conv, !!swarm, !!parent?.mine, depth)
  if (!makeRoom(from, conv, wanted, Buffer.byteLength(text ?? ''))) {
    state.dropped++
    return saveSoon()
  }
  link()
  let extra: Partial<InboxItem> = {}
  if (m.type === DOC) extra = { document: String(m.body.displayName).slice(0, 200) }
  if (m.type === FILE) {
    const f = addFile(m.id, conv, m.body)
    f.auto = trusted(from, conv) && autoFetch(f)
    extra = { file: true, loading: f.auto }
  }
  const at = new Date(Number(m.body.timestamp) * 1000)
  state.inbox.push({
    author: from,
    from: state.peers[from]?.name ?? from,
    ...(swarm && { swarm: swarm.name }),
    text,
    ...extra,
    at: (isNaN(at.getTime()) ? new Date() : at).toISOString(),
    id: m.id,
    conv,
    got: Date.now(),
    next: 0,
    tries: 0,
    wakes: wanted,
  })
  saveSoon()
  setImmediate(safely(keepFetching))
  wakeReaders()
  setImmediate(safely(pump))
}

// The sending limit only holds on our side: a modified peer would ignore it, so it is checked here.
// Messages that wake nobody pile up: the oldest one gives way. Returns false if there is no room.
// Strangers of a group share a single quota: a peer could invite many of them.
const weight = (i: InboxItem) => Buffer.byteLength(i.text ?? '') + 300
function sameSource(from: string, conv: string, wanted: boolean) {
  const known = trusted(from, conv)
  return (i: InboxItem) => i.wakes === wanted && (known ? i.author === from : !trusted(i.author, i.conv))
}
const weigh = (items: InboxItem[]) => items.reduce((n, i) => n + weight(i), 0)
function makeRoom(from: string, conv: string, wanted: boolean, size: number): boolean {
  const mine = sameSource(from, conv, wanted)
  let unread = weigh(state.inbox.filter(mine))
  while (!wanted && unread + size > MAX_UNREAD_BYTES) {
    const old = state.inbox.find(mine)
    if (!old) break
    unread -= weight(old)
    state.inbox.splice(state.inbox.indexOf(old), 1)
    state.dropped++
  }
  return size <= MAX_MESSAGE && unread + size <= MAX_UNREAD_BYTES
}

/** Edited or deleted by its author while still in the inbox. */
export function updated(m: SwarmMessage): void {
  const item = state.inbox.find((i) => i.id === m.id)
  if (!item || item.document) return
  const text = m.body.body ?? ''
  if (item.file ? !m.body.fileId : !text) state.inbox = state.inbox.filter((i) => i !== item)
  else if (!item.file) {
    const others = state.inbox.filter((i) => i !== item).filter(sameSource(item.author, item.conv, item.wakes))
    const size = Buffer.byteLength(text)
    if (size <= MAX_MESSAGE && weigh(others) + size <= MAX_UNREAD_BYTES) item.text = text
    else state.dropped++
  }
  saveSoon()
}

export function ack(items: InboxItem[]): void {
  const ids = new Set(items.map((i) => i.id))
  state.inbox = state.inbox.filter((i) => !ids.has(i.id))
  save()
}
/** This message and the previous ones of its conversation, except those the agent has not seen yet. */
export const upTo = (item: InboxItem): InboxItem[] =>
  state.inbox
    .slice(0, state.inbox.indexOf(item) + 1)
    .filter((i) => i === item || (i.conv === item.conv && i.read && !i.loading))

export function shown({ conv, author, from, swarm, text, file, document, at, id }: InboxItem): ShownMessage {
  const f = file && state.files[id]
  return {
    from: state.peers[author]?.name ?? roster(conv)[author] ?? from,
    ...(!trusted(author, conv) && { unverified: true }),
    ...(swarm && { swarm }),
    ...(text && { text }),
    ...(f && {
      file: {
        name: f.name,
        size: f.size,
        ...(f.done ? { path: f.path } : { missing: `not received yet: jami-agent get-file ${id}` }),
      },
    }),
    ...(document && { document }),
    at,
    id,
  }
}

export function asHistory(m: SwarmMessage): Record<string, unknown> | undefined {
  const { body } = m
  if (!['text/plain', FILE, DOC].includes(m.type) || body.body?.startsWith(JOIN)) return
  const deleted = m.type === FILE ? !body.fileId : m.type === 'text/plain' && !body.body
  const reactions = (m.reactions ?? []).map((r) => ({ from: nameOf(r.author), emoji: r.body }))
  const content = () => {
    if (deleted) return { deleted: true }
    if (m.type === FILE) return { file: { name: safeName(body.displayName), size: Number(body.totalSize) } }
    return m.type === DOC ? { document: body.displayName } : { text: body.body }
  }
  return {
    id: m.id,
    from: nameOf(body.author),
    at: new Date(Number(body.timestamp) * 1000).toISOString(),
    ...content(),
    ...((m.editions?.length ?? 0) > 1 && !deleted && { edited: true }),
    ...(reactions.length && { reactions }),
    ...(body['reply-to'] && { reply_to: body['reply-to'] }),
  }
}
