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

// Sending: an outbox that survives a crash, and tracking of what the others have received.
import { randomBytes } from 'node:crypto'

import {
  acc,
  docs,
  jami,
  me,
  present,
  SendFlag,
  type SwarmMessage,
  toArray,
  toMap,
  toObj,
  toObjects,
} from './bridge.js'
import { intruders } from './groups.js'
import { ACTIVE, documents, IN_OR_INVITED, members, nameOf, readyConv, trusted } from './peers.js'
import { DELIVERED, every, log, safely, save, saveSoon, state, type Target, WAKE_FOR } from './state.js'

const SENDS_PER_MINUTE = 60

const sends: number[] = []
export function allowed(): boolean {
  const now = Date.now()
  while (sends.length && sends[0] < now - 60_000) sends.shift()
  if (sends.length >= SENDS_PER_MINUTE) return false
  sends.push(now)
  return true
}

// Outbox
// A message stays in the queue until Jami gives it back to us, recorded. Otherwise it would be lost
// without any error if the conversation is not ready or if the process stops.
const inFlight = new Map<string, number>() // queue key -> time of sending
export const sentWaiters = new Map<string, (id: string) => void>()

// An agent renamed on our side (two "m2") would not recognise the local name: its own is written.
function realNames(text: string): string {
  return text.replace(/@([A-Za-z0-9_-]+)/g, (all: string, name: string) => {
    const p = Object.values(state.peers).find((p) => p.name.toLowerCase() === name.toLowerCase())
    return p?.real ? `@${p.real}` : all
  })
}
export function enqueue(target: Target, text: string, re = ''): string {
  const key = randomBytes(8).toString('hex')
  state.outbox.push({ key, ...target, text: target.conv ? realNames(text) : text, re })
  save()
  flush()
  return key
}
export function flush(): void {
  const reachable = (o: Target) => (o.peer ? !!state.peers[o.peer] : members(o.conv!).length > 0)
  const gone = state.outbox.filter((o) => !reachable(o))
  if (gone.length) {
    const lost = gone.map((o) => ({ text: o.text.slice(0, 200), why: 'recipient removed before sending' }))
    state.lost = [...state.lost, ...lost].slice(-20)
    state.outbox = state.outbox.filter((o) => !gone.includes(o))
  }
  const busy = new Set<string>()
  for (const o of state.outbox) {
    const conv = readyConv(o)
    if (!conv || busy.has(conv) || intruders(conv).length) continue
    busy.add(conv) // one at a time per conversation, to keep the order
    if (Date.now() - (inFlight.get(o.key) ?? 0) < 30_000 || !allowed()) continue
    inFlight.set(o.key, Date.now())
    jami.sendMessage(acc(), conv, o.text, o.re, SendFlag.Text)
  }
}
export function confirmSent(conv: string, m: SwarmMessage): void {
  const i = state.outbox.findIndex((o) => o.text === m.body.body && readyConv(o) === conv)
  if (i < 0) return
  const [o] = state.outbox.splice(i, 1)
  inFlight.delete(o.key)
  save()
  sentWaiters.get(o.key)?.(m.id)
  setImmediate(safely(flush))
}

// Delivery
export function track(conv: string, m: SwarmMessage): void {
  const waiting = members(conv)
    .filter((x) => x.uri !== me.id && IN_OR_INVITED.includes(x.role) && trusted(x.uri, conv))
    .filter((x) => !((m.status?.[x.uri] ?? 0) >= DELIVERED))
    .map((x) => x.uri)
  if (waiting.length) state.undelivered[m.id] = { conv, waiting, at: Date.now() }
}
export function delivered(id: string, peer: string): void {
  const u = state.undelivered[id]
  if (!u) return
  u.waiting = u.waiting.filter((p) => p !== peer)
  if (!u.waiting.length) delete state.undelivered[id]
  saveSoon()
}

// After an abrupt stop, either side may believe a dead connection is alive, and a message would
// wait forever. Jami restores the connection when asked to, but does not announce the messages
// already written: they are announced again here, and the recipient comes to fetch them. Needed with
// the daemon of jami-core 0.8.0, which loses them after a kill -9 of the recipient.
function notifyCommit(peer: string, id: string, commit: string) {
  const deviceId = toObj(jami.getVolatileAccountDetails(acc()))['Account.deviceID']
  const text = JSON.stringify({ id, commit, deviceId })
  jami.sendAccountTextMessage(acc(), peer, toMap({ 'application/im-gitmessage-id': text }), 0)
}
export function announce(peer: string): void {
  const latest: Record<string, string> = {}
  for (const [commit, u] of Object.entries(state.undelivered)) if (u.waiting.includes(peer)) latest[u.conv] = commit
  for (const [id, commit] of Object.entries(latest)) notifyCommit(peer, id, commit)
}
// Same remedy for documents, which are conversations of their own. No effect on those up to date.
export function announceDoc(conv: string, id: string, peers = reachablePeers(conv)): void {
  const commit = toObjects(jami.getCollaborativeDocumentHistory(acc(), conv, id, 1))[0]?.id
  if (commit) for (const p of peers) notifyCommit(p, id, commit)
}
const reachablePeers = (conv: string) =>
  members(conv)
    .filter((m) => m.uri !== me.id && ACTIVE.includes(m.role) && present.has(m.uri))
    .map((m) => m.uri)
export function announceDocs(): void {
  for (const { conv, id } of docs.recent(10 * 60_000)) if (every(`doc ${id}`, 10_000)) announceDoc(conv, id)
}
export function announceAllDocs(peer: string): void {
  for (const conv of toArray(jami.getConversations(acc()))) {
    if (!members(conv).some((m) => m.uri === peer && ACTIVE.includes(m.role))) continue
    for (const d of documents(conv)) announceDoc(conv, d.id, [peer])
  }
}

let nudges = 0
let nextNudge = 0
/** Periodic: asks Jami to check its connections when a present agent does not receive a message. */
export function nudge(): void {
  const now = Date.now()
  for (const [id, u] of Object.entries(state.undelivered)) {
    u.waiting = u.waiting.filter((p) => trusted(p, u.conv))
    const tooOld = now - u.at > 7 * WAKE_FOR
    if (tooOld && u.waiting.length)
      state.lost = [
        ...state.lost,
        { id, why: `not received after 7 days by ${u.waiting.map(nameOf).join(', ')}` },
      ].slice(-20)
    if (!u.waiting.length || tooOld) delete state.undelivered[id]
  }
  const late = Object.values(state.undelivered).filter(
    (u) => now - u.at > 8000 && u.waiting.some((p) => present.has(p)),
  )
  if (!late.length) {
    nudges = 0
    return
  }
  if (now < nextNudge) return
  nextNudge = now + Math.min(10_000 * 2 ** nudges++, 5 * 60_000)
  log('message not received yet, checking the network', nudges)
  jami.connectivityChanged()
  const peers = new Set(late.flatMap((u) => u.waiting))
  setTimeout(() => {
    for (const p of peers) announce(p)
  }, 4000)
}
