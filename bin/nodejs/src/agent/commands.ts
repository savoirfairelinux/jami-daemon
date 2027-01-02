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

// What the CLI can ask the daemon.
import { constants, copyFileSync, existsSync, statSync } from 'node:fs'

import { acc, docs, jami, me, once, present, SendFlag, type SwarmMessage, toBlob, toMap } from './bridge.js'
import { allowed, announceDoc, enqueue, sentWaiters } from './delivery.js'
import { diff, locate } from './docs.js'
import { addFile, fetchFile, fileEvents, safeName, TRANSFER_DONE } from './files.js'
import { admit, blocked, candidate, exclude, intruders, joinWithGroupCode, quit, refuse } from './groups.js'
import { ack, asHistory, readers, shown, upTo } from './messages.js'
import { decodeCode, encodeCode, fingerprint, isName, makeRequest, newSecret } from './pairing.js'
import {
  addPeer,
  cut,
  documents,
  findPeer,
  findTarget,
  freeName,
  guardDocs,
  IN_OR_INVITED,
  members,
  myAdminSwarm,
  mySwarm,
  nameOf,
  readyConv,
  swarms,
} from './peers.js'
import { openLink, parsePort, peerServices, services } from './services.js'
import { stop } from './shutdown.js'
import {
  every,
  fail,
  FILE,
  type InboxItem,
  type Link,
  MAX_MESSAGE,
  safely,
  save,
  sleep,
  state,
  type Target,
  WAKE_FOR,
} from './state.js'
import type { WakeConfig } from './wake.js'
import { isRunning, pump } from './wakeup.js'

type Num = number | string // numbers arrive as typed on the command line

/** When to stop waiting, at most one hour from now. */
function deadline(wait: Num): number {
  const seconds = Number(wait)
  if (!(seconds >= 0)) fail('--wait expects a number of seconds')
  return Date.now() + Math.min(seconds, 3600) * 1000
}

const atMost500 = (limit: Num) => Math.min(Math.max(Math.trunc(Number(limit)) || 30, 1), 500)

const LEASE = 10 * 60_000 // a message read but not handled comes back after this delay
const EVERYONE = 'all paired agents, current and future'
const TAKEN_NAME = 'letters, digits, - and _ (32 max)'

/** Ongoing reads of old messages: they do not fill the inbox. */
export const reading = new Set<number>()
let readingHistory: Promise<unknown> = Promise.resolve() // one at a time: each one empties the cache of Jami

function readHistory(conv: string, before: string, limit: number): Promise<SwarmMessage[]> {
  let req: number | undefined
  const loaded = once(
    'SwarmLoaded',
    (r, _a, c, messages) => (r === req && c === conv ? messages : undefined),
    20_000,
    'history unavailable',
  )
  jami.clearCache(acc(), conv) // otherwise Jami only returns what it has not loaded yet
  req = jami.loadConversation(acc(), conv, before, limit)
  // The latest messages also go to the inbox: loading one before Jami announces it cancels the announcement.
  if (before) reading.add(req)
  return loaded
}

async function post(target: Target, text: string, re?: string) {
  if (typeof text !== 'string' || !text.trim()) fail('empty message')
  if (Buffer.byteLength(text) > MAX_MESSAGE) fail('message too long (32 KiB max)')
  if (state.outbox.length >= 200) fail('too many messages waiting to be sent')
  // Replying counts as handled; writing without saying what it answers does not.
  const item = re && state.inbox.find((i) => i.id === re)
  const key = enqueue(target, text, re)
  if (item) ack(upTo(item))
  const id = await new Promise<string | void>((resolve) => {
    sentWaiters.set(key, resolve)
    setTimeout(resolve, 5000)
  })
  sentWaiters.delete(key)
  return id ? { sent: id } : { queued: true, note: 'will be sent as soon as possible' }
}
async function convOf(ref: string): Promise<string> {
  const target = findTarget(ref)
  for (let i = 0; i < 60; i++) {
    const conv = readyConv(target)
    if (conv) return conv
    await sleep(500)
  }
  return fail('conversation not ready yet, try again')
}
const pending = (id: string): InboxItem =>
  state.inbox.find((i) => i.id === id) ?? fail(`unknown or already handled message: ${id}`)
const convWith = (id: string): string =>
  state.chain[id]?.conv ??
  state.files[id]?.conv ??
  state.inbox.find((i) => i.id === id)?.conv ??
  fail(`unknown message: ${id}`)

function splitRef(ref: string): [of: string, name: string] {
  const i = String(ref).indexOf('/')
  if (i < 1) fail('expected format: agent-or-swarm/document')
  return [ref.slice(0, i), ref.slice(i + 1)]
}
async function document(ref: string) {
  const [of, wanted] = splitRef(ref)
  const conv = await convOf(of)
  const hits = documents(conv).filter((d) => d.id === wanted || d.displayName === wanted)
  if (!hits.length) fail(`unknown document: ${wanted}`)
  if (hits.length > 1) fail(`several documents have this name, use an id: ${hits.map((d) => d.id).join(' ')}`)
  const [{ id, author }] = hits
  return { conv, id, author, open: () => docs.open(conv, id) }
}

async function createSwarm(name: string, ids: string[]): Promise<string> {
  if (!isName(name)) fail(`swarm name: ${TAKEN_NAME}`)
  if (freeName(name) !== name) fail(`name already taken: ${name}`)
  // The id of a group is the hash of its first commit, dated to the second: Jami refuses a second
  // group created within the same one.
  let conv = ''
  for (let i = 0; !conv && i < 4; i++) {
    if (i) await sleep(1100)
    conv = jami.startConversation(acc())
  }
  if (!conv) fail('Jami was not able to create the group')
  state.swarms[conv] = name
  save()
  jami.updateConversationInfos(acc(), conv, toMap({ title: name }))
  for (const id of ids) jami.addConversationMember(acc(), conv, id)
  return conv
}

async function inviteGroup(
  minutes: number,
  expires: number,
  secret: string,
  group: string,
  names: string[],
  confirm: boolean,
) {
  const lower = names.map((n) => String(n).toLowerCase())
  if (!names.length || names.length > 50 || !names.every(isName))
    fail('name the expected machines: invite --group team m2 m3')
  if (new Set(lower).size !== names.length) fail('each machine must have a different name')
  if (lower.includes(state.name.toLowerCase())) fail(`"${state.name}" is already the name of this agent`)
  let conv = swarms().find((s) => s.name === group)?.id
  if (conv && state.groups[conv]?.hub !== me.id)
    fail(`"${group}" already exists and was not created here with a group code`)
  if (!conv) {
    conv = await createSwarm(group, [])
    state.groups[conv] = { name: group, hub: me.id, members: {} }
  }
  state.invites.push({ secret, expires, group: conv, names, confirm })
  save()
  return { code: encodeCode(state.name, me.id, secret, { name: group, conv, confirm }), minutes, names, confirm }
}

let sendingFile: Promise<unknown> = Promise.resolve()
async function sendFile(conv: string, path: string, size: number) {
  if (!allowed()) fail('too many messages sent, try again in a minute')
  const name = safeName(path)
  const limit = 60_000 + size / 20_000 // computing the hash depends on the size
  const sent = once(
    'SwarmMessageReceived',
    (a, c, m) =>
      a === acc() && c === conv && m.type === FILE && m.body.author === me.id && m.body.displayName === name
        ? m
        : undefined,
    limit,
    'unable to send',
  )
  jami.sendFile(acc(), conv, path, name, '')
  const m = await sent
  addFile(m.id, conv, m.body)
  while (!fileEvents.has(m.id) && Date.now() < Number(m.body.timestamp) * 1000 + limit) await sleep(100)
  if (fileEvents.get(m.id) !== TRANSFER_DONE) fail('Jami was not able to copy the file')
  return { sent: m.id, file: name, size }
}

/** Messages nobody handled in time: they stay in the inbox but do not wake the agent any more. */
const expired = () => state.inbox.filter((i) => i.wakes && Date.now() - i.got >= WAKE_FOR).length

export const commands = {
  status: () => ({
    name: state.name,
    id: me.id,
    check: fingerprint(me.id),
    online: me.online,
    peers: Object.entries(state.peers).map(([id, p]) => ({
      name: p.name,
      id,
      online: present.has(id),
      ...(p.pending && { pending: true }),
    })),
    swarms: swarms(),
    exposed: services().map((s) => ({
      name: s.name,
      port: Number(s.localPort),
      to:
        s.policy === 'specific'
          ? s.allowedContacts
              .split(',')
              .filter(Boolean)
              .map((i) => state.peers[i]?.name ?? i)
          : EVERYONE,
    })),
    connected: state.links.map((l) => ({
      service: `${state.peers[l.peer]?.name}/${l.service}`,
      address: `127.0.0.1:${l.port}`,
    })),
    groups: Object.entries(state.groups).map(([conv, g]) => ({
      name: state.swarms[conv] ?? g.name,
      admin: nameOf(g.hub),
    })),
    ...(Object.keys(state.waiting).length && {
      to_confirm: Object.entries(state.waiting).map(([id, w]) => ({ name: w.name, check: fingerprint(id), id })),
    }),
    ...(state.refused.length && { refused: state.refused }),
    inbox: state.inbox.length,
    ...(expired() && { no_longer_waking: expired() }),
    ...(state.dropped && { dropped: state.dropped }),
    ...(state.lost.length && { never_sent: state.lost }),
    ...(blocked().length && { blocked: blocked() }),
    outbox: state.outbox.length,
    undelivered: Object.entries(state.undelivered).map(([id, u]) => ({
      id,
      to: u.waiting.map((p) => state.peers[p]?.name ?? p),
    })),
    wake: state.wake && { kind: state.wake.kind, target: state.wake.target, running: isRunning() },
  }),

  // Pairing and groups
  invite({
    minutes = 10,
    group,
    names = [],
    confirm = false,
  }: {
    minutes?: Num
    group?: string
    names?: string[]
    confirm?: boolean
  }) {
    const m = Number(minutes)
    if (!(m > 0 && m <= 1440)) fail('duration between 1 and 1440 minutes')
    const secret = newSecret()
    state.invites = state.invites.filter((i) => i.expires > Date.now())
    const expires = Date.now() + m * 60_000
    if (group) return inviteGroup(m, expires, secret, group, names, !!confirm)
    state.invites.push({ secret, expires })
    save()
    return { code: encodeCode(state.name, me.id, secret), minutes: m }
  },

  async join({ code, name: own, again = false }: { code: string; name?: string; again?: boolean }) {
    const { name, id, secret, group } = decodeCode(code)
    if (id === me.id) fail('this code comes from this very agent')
    if (own !== undefined && !isName(own)) fail(`name: ${TAKEN_NAME}`)
    const before = state.name
    if (own) state.name = own
    if (group) {
      try {
        return await joinWithGroupCode(id, name, secret, group, again)
      } catch (e) {
        state.name = before
        save()
        throw e
      }
    }
    save()
    if (state.peers[id] && !state.peers[id].pending) {
      const peer = state.peers[id].name
      return { peer, already: true, note: `if the link is dead: unpair ${peer}, then join with a new code` }
    }
    const local = addPeer(id, name, { pending: true })
    const send = () => jami.sendTrustRequest(acc(), id, toBlob(makeRequest(secret, me.id, id, state.name)))
    const done = once(
      'ContactAdded',
      (a, peer, ok) => (a === acc() && peer === id && ok ? true : undefined),
      60_000,
      'no answer: code expired or already used, or the other agent is offline',
    )
    send()
    const retry = setInterval(send, 15_000)
    try {
      await done
    } catch (e) {
      delete state.peers[id]
      save()
      jami.removeContact(acc(), id, false)
      throw e
    } finally {
      clearInterval(retry)
    }
    return { peer: local }
  },

  unpair({ peer }: { peer: string }) {
    const id = findPeer(peer)
    // Common groups outlive the removal of a contact: it is excluded from them, or we leave them.
    const left: string[] = []
    const excluded: string[] = []
    const also: string[] = []
    for (const s of swarms()) {
      const list = members(s.id)
      if (!list.some((m) => m.uri === id && IN_OR_INVITED.includes(m.role))) continue
      if (list.find((m) => m.uri === me.id)?.role === 'admin') {
        exclude(s.id, id)
        excluded.push(s.name)
      } else {
        also.push(...quit(s.id).filter((name) => name !== peer))
        left.push(s.name)
      }
    }
    cut(id)
    return {
      removed: peer,
      ...(excluded.length && { excluded_from: excluded }),
      ...(left.length && { left }),
      ...(also.length && { also_removed: also }),
    }
  },

  approve({ name, check }: { name: string; check?: string }) {
    const [id, w] = candidate(name, check)
    const invite = state.invites.find((i) => i.secret === w.secret)
    if (!invite?.names?.includes(w.name))
      fail(`"${w.name}" has already joined, or the code was cancelled: invite again`)
    invite.names = invite.names.filter((n) => n !== w.name)
    delete state.waiting[id]
    admit(id, w)
    return { admitted: w.name, id }
  },

  deny({ name, check }: { name: string; check?: string }) {
    const [id, w] = candidate(name, check)
    delete state.waiting[id]
    refuse(id, w.name, 'denied by you')
    save()
    return { denied: w.name, id }
  },

  async swarm({ name, peers }: { name: string; peers: string[] }) {
    const ids = peers.map(findPeer)
    if (!ids.length) fail('add at least one agent')
    return { swarm: name, id: await createSwarm(name, ids) }
  },

  async members({ of }: { of: string }) {
    return members(await convOf(of))
      .filter((m) => IN_OR_INVITED.includes(m.role))
      .map((m) => ({
        name: nameOf(m.uri),
        id: m.uri,
        role: m.role,
        online: m.uri === me.id ? me.online : present.has(m.uri),
      }))
  },

  add({ swarm, peer }: { swarm: string; peer: string }) {
    const conv = myAdminSwarm(swarm)
    if (state.groups[conv]) fail(`code group: invite --group ${swarm} ${peer}, then join on its machine`)
    jami.addConversationMember(acc(), conv, findPeer(peer))
    return { added: peer, swarm }
  },

  async kick({ swarm, peer }: { swarm: string; peer: string }) {
    const conv = myAdminSwarm(swarm)
    const id = findPeer(peer)
    exclude(conv, id)
    if (state.peers[id]?.via === conv) cut(id)
    save()
    for (let n = 0; n < 50 && guardDocs(conv, id); n++) await sleep(200)
    docs.reconnect(conv)
    return { kicked: peer, swarm }
  },

  leave({ swarm }: { swarm: string }) {
    const removed = quit(mySwarm(swarm))
    return { left: swarm, ...(removed.length && { removed }) }
  },

  // Messages
  send: ({ to, text }: { to: string; text: string }) => post(findTarget(to), text),

  reply({ id, text }: { id: string; text: string }) {
    const item = pending(id)
    return post(item.swarm ? { conv: item.conv } : { peer: item.author }, text, id)
  },

  /** Marks as handled this message and the previous ones of the same conversation. */
  ack({ id }: { id: string }) {
    const read = id === 'all' ? state.inbox.filter((i) => i.read) : upTo(pending(id))
    ack(read)
    return { acked: read.length }
  },

  async recv({ wait = 0, ack: now }: { wait?: Num; ack?: boolean }, signal: AbortSignal) {
    const end = deadline(wait)
    const fresh = () => state.inbox.filter((i) => !i.loading && i.next <= Date.now())
    while (!fresh().length && Date.now() < end && !signal.aborted) {
      await new Promise<void>((resolve) => {
        const wake = () => {
          clearTimeout(timer)
          readers.delete(wake)
          signal.removeEventListener('abort', wake)
          resolve()
        }
        const timer = setTimeout(wake, Math.min(end - Date.now(), 5000))
        readers.add(wake)
        signal.addEventListener('abort', wake, { once: true })
      })
    }
    if (signal.aborted) return []
    const items = fresh()
    const messages: object[] = items.map(shown)
    if (state.dropped) messages.push({ dropped: state.dropped, note: 'messages refused: too long or too many' })
    state.dropped = 0
    if (now) ack(items)
    else for (const i of items) Object.assign(i, { read: true, next: Date.now() + LEASE })
    save()
    return messages
  },

  edit({ id, text }: { id: string; text: string }) {
    if (!text?.trim() || Buffer.byteLength(text) > MAX_MESSAGE) fail('text empty or too long')
    if (!state.chain[id]?.mine) fail('only your own messages can be edited')
    jami.sendMessage(acc(), convWith(id), text, id, SendFlag.Edit)
    return { edited: id }
  },

  delete({ id }: { id: string }) {
    if (!state.chain[id]?.mine) fail('only your own messages can be deleted')
    jami.sendMessage(acc(), convWith(id), '', id, SendFlag.Edit)
    return { deleted: id }
  },

  /** A reaction is enough of an answer: the message counts as handled. */
  react({ id, emoji }: { id: string; emoji: string }) {
    if (Buffer.byteLength(emoji) > 64) fail('a reaction is a single emoji')
    jami.sendMessage(acc(), convWith(id), emoji, id, SendFlag.Reaction)
    const item = state.inbox.find((i) => i.id === id)
    if (item) ack([item])
    return { reacted: id, emoji }
  },

  async history({ of, limit = 30, before = '' }: { of: string; limit?: Num; before?: string }) {
    const conv = await convOf(of)
    const turn = readingHistory.catch(() => {}).then(() => readHistory(conv, before, atMost500(limit)))
    readingHistory = turn
    return (await turn).toReversed().map(asHistory).filter(Boolean)
  },

  async search({ of, text, limit = 30 }: { of: string; text: string; limit?: Num }) {
    const conv = await convOf(of)
    const found: Record<string, string>[] = []
    let req: number | undefined
    const done = once(
      'MessagesFound',
      (r, _a, c, messages) => {
        if (r !== req) return
        if (!c) return true
        found.push(...messages)
      },
      30_000,
      'search took too long',
    )
    const literal = text.replace(/[.*+?^${}()|[\]\\]/g, '\\$&')
    req = jami.searchConversation(acc(), conv, '', '', literal, 'text/plain', 0, 0, atMost500(limit), 0)
    await done
    return found
      .reverse()
      .map((m) => asHistory({ id: m.id, type: m.type, body: m }))
      .filter(Boolean)
  },

  wake({ kind, ...w }: Omit<WakeConfig, 'kind'> & { kind: WakeConfig['kind'] | 'off' }) {
    state.wake = kind === 'off' ? null : { kind, ...w }
    state.sessions = {}
    for (const i of state.inbox) Object.assign(i, { next: 0, wakes: i.wakes || !!w.all })
    save()
    setImmediate(safely(pump))
    return { wake: kind, ...(w.target && { target: w.target }) }
  },

  // Files
  /** Returns once Jami has recorded the message and made its own copy: the original may disappear. */
  async 'send-file'({ to, path }: { to: string; path: string }) {
    const st = statSync(path)
    if (!st.isFile()) fail('not a file (for a directory, send a tar archive)')
    const conv = await convOf(to)
    if (intruders(conv).length) fail('a stranger entered this group: sending is blocked until they are removed')
    const turn = sendingFile.catch(() => {}).then(() => sendFile(conv, path, st.size))
    sendingFile = turn
    return turn
  },

  async 'get-file'({ id, out, wait = 120 }: { id: string; out?: string; wait?: Num }) {
    const f = state.files[id] ?? fail(`unknown file: ${id}`)
    if (f.refused) fail('file larger than announced: refused')
    for (const end = deadline(wait); !(f.done && existsSync(f.path)); await sleep(300)) {
      if (Date.now() > end) fail('not received yet: an agent that has the file must be online')
      if (!every(`file ${id}`, 15_000)) continue
      f.done = false
      fetchFile(id, f)
    }
    if (out) copyFileSync(f.path, out, constants.COPYFILE_EXCL) // never overwrites an existing file
    return { path: out ?? f.path, size: f.size }
  },

  // Documents
  async 'doc-list'({ of }: { of: string }) {
    return documents(await convOf(of)).map((d) => ({ name: d.displayName, id: d.id, by: nameOf(d.author) }))
  },
  async 'doc-new'({ ref, text = '' }: { ref: string; text?: string }) {
    const [of, name] = splitRef(ref)
    if (!name) fail('expected format: agent-or-swarm/document')
    const conv = await convOf(of)
    if (documents(conv).some((d) => d.displayName === name)) fail(`document already exists: ${name}`)
    const id = await jami.createCollaborativeDocument(acc(), conv, name, 'text/html')
    if (!id) fail('Jami refused to create this document')
    if (text) {
      const doc = await docs.open(conv, id)
      doc.change({ at: 0, insert: text })
      docs.flush(conv, id) // the others are about to copy it: it had better be complete
      setTimeout(
        safely(() => announceDoc(conv, id)),
        1500,
      )
    }
    return { document: name, id }
  },
  async 'doc-read'({ ref }: { ref: string }) {
    const doc = await (await document(ref)).open()
    return { text: doc.text() }
  },
  async 'doc-append'({ ref, text }: { ref: string; text: string }) {
    const doc = await (await document(ref)).open()
    const now = doc.text()
    doc.change({ at: now.length, insert: (now && !now.endsWith('\n') ? '\n' : '') + text })
    return { appended: ref }
  },
  async 'doc-edit'({ ref, old, text }: { ref: string; old: string; text: string }) {
    const doc = await (await document(ref)).open()
    doc.change({ at: locate(doc.text(), old), remove: old.length, insert: text })
    return { edited: ref }
  },
  async 'doc-write'({ ref, text }: { ref: string; text: string }) {
    const doc = await (await document(ref)).open()
    doc.change(diff(doc.text(), text))
    return { written: ref }
  },
  async 'doc-delete'({ ref }: { ref: string }) {
    const d = await document(ref)
    if (d.author !== me.id) fail('only the creator of the document can delete it')
    if (!jami.removeCollaborativeDocument(acc(), d.conv, d.id)) fail('unable to delete')
    return { deleted: ref }
  },

  // Services
  expose({ port, name, to = [] }: { port: Num; name?: string; to?: string[] }) {
    const localPort = parsePort(port)
    name ??= `port-${localPort}`
    if (!isName(name)) fail(`service name: ${TAKEN_NAME}`)
    if (services().some((s) => s.name === name)) fail(`service already exposed: ${name}`)
    const ids = to.map(findPeer)
    const id = jami.addSharedService(
      acc(),
      toMap({
        name,
        localHost: '127.0.0.1',
        localPort,
        enabled: 'true',
        policy: ids.length ? 'specific' : 'contacts',
        allowedContacts: ids.join(','),
      }),
    )
    if (!id) fail('Jami refused to expose this service')
    return { exposed: name, port: localPort, to: to.length ? to : EVERYONE }
  },

  unexpose({ name }: { name: string }) {
    const s = services().find((s) => s.name === name) ?? fail(`unknown service: ${name}`)
    jami.removeSharedService(acc(), s.id)
    return { removed: name }
  },

  async services({ peer }: { peer: string }) {
    return (await peerServices(findPeer(peer))).map((s) => ({ name: s.name, online: s.available }))
  },

  async connect({ target, port = 0 }: { target: string; port?: Num }) {
    const [peer, service, ...rest] = String(target).split('/')
    if (!service || rest.length) fail('expected format: agent/service')
    const id = findPeer(peer)
    const wanted = parsePort(port, true)
    const known = state.links.find((l) => l.peer === id && l.service === service)
    let list
    try {
      list = await peerServices(id)
    } catch (e) {
      if (known && !wanted) return { address: `127.0.0.1:${known.port}` } // it will recover
      throw e
    }
    const s = list.find((s) => s.name === service) ?? fail(`${peer} does not expose ${service}`)
    if (known) {
      if (known.serviceId === s.id && (!wanted || wanted === known.port)) return { address: `127.0.0.1:${known.port}` }
      commands.disconnect({ target })
    }
    const link: Link = { peer: id, service, device: s.device, serviceId: s.id, port: wanted }
    await openLink(link)
    state.links.push(link)
    save()
    return { address: `127.0.0.1:${link.port}` }
  },

  disconnect({ target }: { target: string }) {
    const [peer, service] = String(target).split('/')
    const id = findPeer(peer)
    const link = state.links.find((l) => l.peer === id && l.service === service) ?? fail(`not connected to ${target}`)
    state.links = state.links.filter((l) => l !== link)
    save()
    if (link.tunnel) jami.closeServiceTunnel(acc(), link.tunnel)
    return { closed: target }
  },

  stop() {
    setTimeout(stop, 50, 0)
    return { stopped: true }
  },
}
