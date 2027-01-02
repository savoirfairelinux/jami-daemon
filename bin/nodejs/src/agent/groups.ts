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

// Groups opened by a single code: who may enter, and keeping every member linked to the others.
import { acc, docs, jami, me, SendFlag, toBlob, toMap } from './bridge.js'
import { fingerprint, type GroupCode, type Invite, isId, makeRequest } from './pairing.js'
import { ACTIVE, addPeer, cut, guardDocs, IN_OR_INVITED, infos, members, peerConv, readyConv, roster } from './peers.js'
import {
  every,
  fail,
  type Group,
  JOIN,
  type JoinRequest,
  lastTry,
  log,
  safely,
  save,
  saveSoon,
  sleep,
  state,
} from './state.js'

const same = (a: string, b: string) => a.toLowerCase() === b.toLowerCase()

export function refuse(from: string, name: string, why: string): void {
  // Without a valid proof it may be mere noise: anybody can send some, and it must not fill the log.
  if (name || every('request without proof', 60_000)) log('request refused', from, name, why)
  if (name && !state.refused.some((r) => r.id === from && r.name === name && r.why === why))
    state.refused = [...state.refused, { name, id: from, why, at: new Date().toISOString() }].slice(-20)
  saveSoon()
  if (!state.peers[from]) jami.discardTrustRequest(acc(), from)
}

export function joinGroup({ invite, name }: { invite: Invite; name: string }, from: string, conv: string): void {
  const id = invite.group!
  const group = state.groups[id]
  if (!group?.members) return
  const known = group.members[from]
  if (known && same(name, known)) return admit(from, { name: known, group: id, conv }) // resumes an interrupted entry
  if (state.waiting[from]) return
  // A right code with an unexpected or taken name: the code probably leaked, so it is reported.
  const names = invite.names ?? []
  const slot = names.find((n) => same(n, name))
  if (!slot) {
    // Without human approval, allowing another try would mean letting names be guessed.
    if (!invite.confirm && names.length) {
      invite.names = []
      log('group code cancelled: wrong name')
    }
    return refuse(from, name, 'name not expected or already used with this code')
  }
  const request: JoinRequest = { name: slot, group: id, conv, secret: invite.secret, at: Date.now() }
  if (invite.confirm) {
    if (Object.keys(state.waiting).length >= 50) return refuse(from, name, 'too many pending requests')
    state.waiting[from] = request // several may claim the same name: the fingerprint tells them apart
  } else {
    invite.names = names.filter((n) => n !== slot) // slot taken before accepting
    admit(from, request)
  }
  save()
}

export function admit(from: string, { name, group, conv }: Pick<JoinRequest, 'name' | 'group' | 'conv'>): void {
  const g = state.groups[group]
  if (!state.peers[from]) addPeer(from, name, { conv, via: group })
  ;(g.members ??= {})[from] = name
  delete g.seen?.[from]
  save()
  if (conv) jami.acceptConversationRequest(acc(), conv)
  else if (!peerConv(from)) jami.acceptTrustRequest(acc(), from)
  lastTry.delete(`add ${group} ${from}`)
  log('agent admitted to the group', from)
  setImmediate(safely(meet))
}

export function candidate(name: string, code?: string): [id: string, request: JoinRequest] {
  const all = Object.entries(state.waiting).filter(([, w]) => same(w.name, name))
  if (!all.length) fail(`nothing to approve for: ${name}`)
  return (
    all.find(([id]) => fingerprint(id) === String(code ?? '').toLowerCase()) ??
    fail(`fingerprint required, as displayed on machine "${name}": approve ${name} <fingerprint>`)
  )
}

/** Requests from members whose admission has not reached us yet. */
export const held = new Map<string, { payload: Uint8Array; conv: string; at: number }>()
export function meetGroup(from: string, payload: Uint8Array, conv: string): void {
  let group: unknown
  try {
    group = JSON.parse(Buffer.from(payload).toString('utf8')).group
  } catch {
    // Not a request from a group member.
  }
  if (payload.length > 1024 || !isId(group) || !state.groups[group])
    return refuse(from, '', 'unknown, expired or already used code')
  const name = roster(group)[from]
  if (name && members(group).some((m) => m.uri === from && ACTIVE.includes(m.role))) {
    held.delete(from)
    if (!state.peers[from]) addPeer(from, name, { conv, via: group })
    if (conv) jami.acceptConversationRequest(acc(), conv)
    else jami.acceptTrustRequest(acc(), from)
    return log('group member paired', from)
  }
  const at = held.get(from)?.at ?? Date.now()
  if (Date.now() - at > 10 * 60_000 || (held.size >= 50 && !held.has(from))) {
    held.delete(from)
    return refuse(from, '', 'not a member of the group')
  }
  held.set(from, { payload, conv, at })
}

// What only the creator does: publish the list, bring in those admitted, remove anybody else.
function manage(conv: string, g: Group, role: Record<string, string>, names: Record<string, string>) {
  const description = Object.entries(names)
    .map(([id, n]) => `${n}=${id}`)
    .join(' ')
  if (infos(conv).description !== description && every(`roster ${conv}`, 3000))
    jami.updateConversationInfos(acc(), conv, toMap({ description }))
  for (const id of Object.keys(g.members ?? {})) {
    if (ACTIVE.includes(role[id])) {
      ;(g.seen ??= {})[id] = true
    } else if (g.seen?.[id] && role[id] !== 'banned') {
      // Left on its own: it is not brought back.
      delete g.members![id]
      delete g.seen[id]
      saveSoon()
    } else if (every(`add ${conv} ${id}`, 30_000)) jami.addConversationMember(acc(), conv, id)
  }
  for (const [id, r] of Object.entries(role)) {
    if (names[id] || !IN_OR_INVITED.includes(r) || !every(`kick ${conv} ${id}`, 30_000)) continue
    refuse(id, 'unknown', `added to group "${g.name}" by another member: removed`)
    jami.removeConversationMember(acc(), conv, id)
  }
}

/** Periodic: brings each group to its expected state. */
export function meet(): void {
  for (const [conv, g] of Object.entries(state.groups)) {
    const role = Object.fromEntries(members(conv).map((m) => [m.uri, m.role]))
    if (!Object.keys(role).length) continue
    const names = roster(conv)
    if (g.hub === me.id) manage(conv, g, role, names)
    // Excluded, or left on its own: cut everywhere, live document channels included. The list must
    // have been received, which is the case once it names us.
    for (const [id, p] of Object.entries(state.peers)) {
      if (p.via !== conv || !names[me.id] || names[id] || IN_OR_INVITED.includes(role[id])) continue
      cut(id)
      guardDocs(conv)
      docs.reconnect(conv)
    }
    for (const [id, r] of Object.entries(role)) {
      if (id === me.id || id === g.hub || !names[id] || !ACTIVE.includes(r) || !ACTIVE.includes(role[me.id])) continue
      // Only one of the two sends the request, otherwise they would cross.
      if (!state.peers[id] && me.id < id) addPeer(id, names[id], { pending: true, via: conv })
      const p = state.peers[id]
      if (p?.pending && p.via === conv && every(`meet ${id}`, 15_000))
        jami.sendTrustRequest(acc(), id, toBlob(Buffer.from(JSON.stringify({ v: 1, group: conv }))))
    }
  }
  for (const conv of Object.keys(state.groups)) if (every(`docs ${conv}`, 10_000)) guardDocs(conv)
  for (const [id, w] of Object.entries(state.waiting)) {
    if (Date.now() - w.at <= 12 * 60_000) continue
    delete state.waiting[id]
    refuse(id, w.name, 'not approved in time')
  }
  for (const [from, h] of held) {
    if (state.peers[from]) held.delete(from)
    else meetGroup(from, h.payload, h.conv)
  }
}

export function exclude(conv: string, id: string): void {
  const g = state.groups[conv]
  if (g?.members) {
    delete g.members[id]
    delete g.seen?.[id]
    state.invites = state.invites.filter((i) => i.group !== conv) // the excluded agent may know these codes
    lastTry.set(`kick ${conv} ${id}`, Date.now())
  }
  jami.removeConversationMember(acc(), conv, id)
}
/** Leaves a group, and cuts the agents only known through it. Returns their names. */
export function quit(conv: string): string[] {
  const removed: string[] = []
  for (const [id, p] of Object.entries(state.peers)) {
    if (p.via !== conv) continue
    const other = Object.keys(state.groups).find((c) => c !== conv && roster(c)[id])
    if (other) {
      p.via = other
      continue
    }
    removed.push(p.name)
    cut(id)
  }
  jami.removeConversation(acc(), conv)
  delete state.groups[conv]
  delete state.swarms[conv]
  state.left[conv] = true // the creator, not aware yet, could invite us again
  save()
  return removed
}

// A code group where a member let a stranger in: nothing is written there as long as they stay.
export const intruders = (conv: string): Record<string, string>[] => {
  if (!state.groups[conv]) return []
  const names = roster(conv)
  return members(conv).filter((m) => IN_OR_INVITED.includes(m.role) && !names[m.uri])
}
export const blocked = (): { group: string; intruders: string[] }[] =>
  Object.keys(state.groups)
    .map((c) => ({ group: state.groups[c].name, intruders: intruders(c).map((m) => m.uri) }))
    .filter((b) => b.intruders.length)

export async function joinWithGroupCode(
  hub: string,
  name: string,
  secret: string,
  { name: group, conv, confirm }: GroupCode,
  again: boolean,
): Promise<Record<string, unknown>> {
  const code = makeRequest(secret, me.id, hub, 'code').toString('base64').slice(-40) // recognises this code without keeping it
  const inside = !!readyConv({ conv }) && ACTIVE.includes(members(conv).find((m) => m.uri === me.id)?.role ?? '')
  if (inside && state.groups[conv]?.code === code) {
    meet()
    return { group, already: true }
  }
  // An excluded agent is not told and still believes it is a member. Starting over cuts its links, so
  // it has to be asked for: a wrong code must not be enough. Leaving first would not do: the departure,
  // written at the same time as the new admission, could win over it.
  if (inside) {
    if (!again) fail(`already in "${state.swarms[conv] ?? group}"; if its creator removed this machine, add --again`)
    for (const [id, p] of Object.entries(state.peers)) if (p.via === conv) cut(id)
  }
  delete state.left[conv]
  const previous = state.groups[conv]
  state.groups[conv] = { name: group, hub, code }
  save()
  const known = !!state.peers[hub] && !state.peers[hub].pending
  if (!known) addPeer(hub, name, { pending: true, via: conv })
  save()
  const start = Date.now()
  const request = makeRequest(secret, me.id, hub, state.name)
  const send = () => {
    if (state.peers[hub].pending) jami.sendTrustRequest(acc(), hub, toBlob(request))
    else if (peerConv(hub)) jami.sendMessage(acc(), peerConv(hub), JOIN + request, '', SendFlag.Text)
  }
  const entered = () => {
    if (!readyConv({ conv })) return false
    if (known) return !inside || Date.now() > start + 20_000
    return !!state.peers[hub] && !state.peers[hub].pending
  }
  for (const end = start + (confirm ? 12 * 60_000 : 90_000); Date.now() < end; await sleep(500)) {
    if (entered()) {
      setImmediate(safely(meet))
      return { group, name: state.name, note: 'the other machines of the group pair with each other on their own' }
    }
    if (!state.peers[hub]) break
    if (every(`join ${conv}`, 15_000)) send()
  }
  if (previous)
    state.groups[conv] = previous // a wrong code does not cost a member its place
  else delete state.groups[conv]
  if (!known && !previous && state.peers[hub]) cut(hub)
  save()
  return fail(
    `entry refused or no answer: code expired, "${state.name}" not expected or already in, or creator offline`,
  )
}
