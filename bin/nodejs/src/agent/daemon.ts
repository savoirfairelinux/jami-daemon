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

// Background process: keeps the agent online and answers the CLI on a private Unix socket.
import { randomBytes } from 'node:crypto'
import { rmSync } from 'node:fs'
import { createServer } from 'node:net'

import { JamiInitFlag } from '../index.js'
import {
  acc,
  callbacks,
  docs,
  type Handlers,
  jami,
  me,
  once,
  present,
  toArray,
  toMap,
  toObj,
  toObjects,
} from './bridge.js'
import { commands, reading } from './commands.js'
import { announce, announceAllDocs, announceDocs, delivered, flush, nudge } from './delivery.js'
import { fileEvents, fileReady, keepFetching, TRANSFER_DONE } from './files.js'
import { held, joinGroup, meet, meetGroup } from './groups.js'
import { receive, updated } from './messages.js'
import { checkRequest, cleanName, isId } from './pairing.js'
import { addPeer, catchUp, LATEST, peerConv, watch } from './peers.js'
import { keepOpen } from './services.js'
import { stop } from './shutdown.js'
import { DELIVERED, fail, HOME, log, message, safely, save, SOCK, state } from './state.js'
import { pump } from './wakeup.js'

const mine = (account: string) => account === acc()

const handlers: Handlers = {
  RegistrationStateChanged(a, s) {
    if (!mine(a)) return
    me.online = s === 'REGISTERED'
    if (me.online) me.id ||= toObj(jami.getAccountDetails(a))['Account.username'].replace(/^(ring|jami):/, '')
    log('network', s)
  },
  IncomingTrustRequest(a, conv, from, payload) {
    if (!mine(a)) return
    const ok = checkRequest(payload, from, me.id, state.invites)
    if (state.peers[from] && !ok?.invite.group) {
      // Already paired here, but the other side lost the link.
      if (conv && conv !== peerConv(from)) meetGroup(from, payload, conv)
      return
    }
    if (!ok) return meetGroup(from, payload, conv)
    if (ok.invite.group) return joinGroup(ok, from, conv)
    // Invite consumed and saved before accepting: it cannot be used twice.
    state.invites = state.invites.filter((i) => i !== ok.invite)
    addPeer(from, ok.name, { conv })
    if (conv) jami.acceptConversationRequest(a, conv)
    else jami.acceptTrustRequest(a, from)
    log('agent paired', from)
  },
  ConversationRequestReceived(a, conv, meta) {
    if (!mine(a)) return
    if (state.left[conv]) jami.declineConversationRequest(a, conv)
    else if (state.peers[meta.from]) jami.acceptConversationRequest(a, conv)
    else if (!state.waiting[meta.from] && !held.has(meta.from)) jami.declineConversationRequest(a, conv)
  },
  AccountMessageStatusChanged(a, id, peer, status) {
    if (mine(a) && status >= DELIVERED) delivered(id, peer)
  },
  ContactAdded(a, id, confirmed) {
    if (!mine(a) || !confirmed || !state.peers[id]?.pending) return
    delete state.peers[id].pending
    save()
  },
  ConversationMemberEvent(a, conv) {
    if (mine(a) && state.groups[conv]) setImmediate(safely(meet))
  },
  DataTransferEvent(a, _conv, id, _file, code) {
    if (!mine(a)) return
    if (code >= TRANSFER_DONE) fileEvents.set(id, code)
    if (code === TRANSFER_DONE && state.files[id] && !state.files[id].done) fileReady(id)
  },
  SwarmMessageUpdated(a, _conv, m) {
    if (mine(a)) updated(m)
  },
  CollaborativeDocumentUpdate(a, conv, doc, bytes) {
    if (mine(a)) docs.update(conv, doc, bytes)
  },
  CollaborativeDocumentRemoved(a, conv, doc) {
    if (mine(a)) docs.forget(conv, doc)
  },
  ConversationReady(a, conv) {
    if (!mine(a)) return
    const id = Object.keys(state.peers).find((i) => peerConv(i) === conv)
    if (id && state.peers[id].conv !== conv) {
      // An agent Jami still knows may come back without its request being shown to us: when in
      // doubt, the code it may have used is cancelled.
      if (state.peers[id].conv) state.invites = []
      state.peers[id].conv = conv
      save()
    }
    catchUp(conv)
    flush()
  },
  SwarmLoaded(req, a, conv, messages) {
    if (mine(a) && !reading.delete(req)) for (const m of messages.slice(0, LATEST).toReversed()) receive(conv, m)
  },
  SwarmMessageReceived(a, conv, m) {
    if (mine(a)) receive(conv, m)
  },
  NewBuddyNotification(a, id, status) {
    if (!mine(a)) return
    if (status <= 0) {
      present.delete(id)
      return
    }
    if (!present.has(id))
      setTimeout(() => {
        void safely(() => announce(id))()
        void safely(() => announceAllDocs(id))()
      }, 2000)
    present.add(id)
  },
  ServiceTunnelClosed(a, tunnel, reason) {
    const link = state.links.find((l) => l.tunnel === tunnel)
    if (!mine(a) || !link || reason === 'closed') return
    log('tunnel closed, trying again', link.service, reason)
    setTimeout(keepOpen, 5000, link)
  },
}

// Local socket
type Command = (args: unknown, signal: AbortSignal) => unknown
async function execute(line: string, ready: Promise<void>, signal: AbortSignal) {
  try {
    const { cmd, args } = JSON.parse(line)
    if (!Object.hasOwn(commands, cmd)) fail(`unknown command: ${cmd}`)
    if (cmd !== 'stop') await ready // otherwise a stuck start could not be stopped
    return { ok: await (commands as unknown as Record<string, Command>)[cmd](args ?? {}, signal), stop: cmd === 'stop' }
  } catch (e) {
    return { error: message(e) }
  }
}
const server = createServer((sock) => {
  let buf = ''
  const gone = new AbortController()
  sock.on('close', () => gone.abort())
  sock.on('error', () => gone.abort())
  sock.setEncoding('utf8')
  sock.on('data', async (chunk) => {
    buf += chunk
    if (buf.length > 4 * 1024 * 1024) return sock.destroy()
    if (!buf.includes('\n')) return
    const line = buf
    buf = ''
    const { stop: stopping, ...reply } = await execute(line, ready, gone.signal)
    const answer = JSON.stringify(reply) + '\n'
    // When stopping, the connection stays open until the process dies: the CLI waits for the real end.
    if (stopping) sock.write(answer)
    else sock.end(answer)
  })
})

// Start
function openAccount() {
  const existing = toArray(jami.getAccountList())
  if (!existing.includes(state.account)) {
    // An interrupted first start may leave an account without state, or the opposite. With no paired
    // agent, nothing is lost by starting over; otherwise, better stop than change identity.
    if (Object.keys(state.peers).length) fail('Jami account not found in ' + HOME)
    state.account = existing[0] ?? ''
  }
  if (!state.name) {
    const wanted = process.env.JAMI_AGENT_NAME
    state.name = wanted ? cleanName(wanted) : `agent-${randomBytes(2).toString('hex')}`
    save()
  }
  if (state.account) return
  // Explicit device name: otherwise Jami would publish the name of the machine.
  state.account = jami.addAccount(
    toMap({
      'Account.type': 'RING',
      'Account.displayName': state.name,
      'Account.alias': state.name,
      'Account.deviceName': state.name,
      'Account.archivePassword': '',
      'DHT.PublicInCalls': 'false',
    }),
  )
  save()
}
// After an abrupt stop, Jami and our list may differ: our list prevails.
function reconcile() {
  for (const [id, p] of Object.entries(state.peers))
    if (p.pending && !(p.via && state.groups[p.via])) delete state.peers[id]
  for (const c of toObjects(jami.getContacts(acc())))
    if (!state.peers[c.id] && c.removed !== 'true' && !Number(c.removed)) jami.removeContact(acc(), c.id, false)
  for (const id of Object.keys(state.peers)) watch(id)
  for (const r of toObjects(jami.getTrustRequests(acc()))) {
    if (state.peers[r.from] && r.conversationId) jami.acceptConversationRequest(acc(), r.conversationId)
    else if (!state.waiting[r.from])
      handlers.IncomingTrustRequest!(acc(), r.conversationId, r.from, Buffer.from(r.payload))
  }
}
async function start() {
  const debug = process.env.JAMI_AGENT_DEBUG ? JamiInitFlag.Debug | JamiInitFlag.ConsoleLog : 0
  jami.init(callbacks(handlers), { flags: JamiInitFlag.NoLocalMedia | debug })
  const online = once(
    'RegistrationStateChanged',
    (a, s) => (mine(a) && s === 'REGISTERED' ? true : undefined),
    90_000,
    'unable to join the Jami network',
  )
  online.catch(() => {})
  openAccount()
  await online
  if (!isId(me.id)) fail('unexpected Jami identity')
  reconcile()
  for (const conv of toArray(jami.getConversations(acc()))) catchUp(conv)
  state.links.forEach(keepOpen)
  docs.restore().catch((e) => log('documents', message(e)))
  // Lets the read above find what had already been sent, so as not to send it twice.
  setTimeout(() => {
    flush()
    void pump()
    const tasks = [flush, pump, nudge, meet, keepFetching, announceDocs].map(safely)
    setInterval(() => tasks.forEach((task) => void task()), 5000)
  }, 2000)
  log('ready', me.id)
}

rmSync(SOCK, { force: true }) // the lock guarantees that this socket belongs to a dead daemon
// Assigned in the same tick as the first connection can be accepted.
const { promise: ready, resolve: started, reject: failed } = Promise.withResolvers<void>()
await new Promise<void>((resolve, reject) => server.once('error', reject).listen(SOCK, resolve))
for (const s of ['SIGTERM', 'SIGINT'] as const) process.on(s, () => stop())
// Exits so that systemd, Docker or the next command starts a healthy process.
ready.catch((e) => {
  log('unable to start:', message(e))
  setTimeout(stop, 500, 1)
})
start().then(started, failed)
