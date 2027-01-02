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

// Paired agents, conversations, and the local names given to them.
import { acc, jami, me, present, toArray, toMap, toObj, toObjects } from './bridge.js'
import { cleanName, isId, isName } from './pairing.js'
import { services } from './services.js'
import { fail, type Peer, save, saveSoon, state, type Target } from './state.js'

export const ACTIVE = ['admin', 'member']
export const IN_OR_INVITED = [...ACTIVE, 'invited']

export const watch = (id: string): void => jami.subscribeBuddy(acc(), id, true)
// Reads the last messages again: those already seen are ignored, the others reach the inbox.
export const LATEST = 50 // messages read again when catching up
export const catchUp = (conv: string): number => jami.loadConversation(acc(), conv, '', LATEST)
export const members = (conv: string): Record<string, string>[] => toObjects(jami.getConversationMembers(acc(), conv))
export const infos = (conv: string): Record<string, string> => toObj(jami.conversationInfos(acc(), conv))
export const documents = (conv: string): Record<string, string>[] =>
  toObjects(jami.getCollaborativeDocuments(acc(), conv))
export const peerConv = (id: string): string => toObj(jami.getContactDetails(acc(), id)).conversationId ?? ''
export const nameOf = (id: string): string => (id === me.id ? state.name : (state.peers[id]?.name ?? id))

// A local name never means two things: a peer cannot take somebody else's.
export function freeName(wanted: string, id?: string): string {
  const taken = new Set([
    ...Object.entries(state.peers)
      .filter(([i]) => i !== id)
      .map(([, p]) => p.name),
    ...Object.entries(state.swarms)
      .filter(([i]) => i !== id)
      .map(([, name]) => name),
  ])
  let name = wanted
  for (let n = 2; taken.has(name); n++) name = `${wanted.slice(0, 27)}-${n}`
  return name
}
export function addPeer(id: string, wanted: string, extra: Partial<Peer> = {}): string {
  const name = freeName(wanted, id)
  state.peers[id] = { name, real: wanted, ...extra }
  save()
  watch(id)
  return name
}
const lookup = (ref: string) => Object.entries(state.peers).find(([id, p]) => p.name === ref || id === ref)?.[0]
export const findPeer = (ref: string): string => lookup(ref) ?? fail(`unknown agent: ${ref}`)

// A peer can create a group called like another agent: its name goes first, so that a message meant
// for that agent never ends up in the group.
function swarmName(conv: string, title: string): string {
  const creator = members(conv).find((m) => m.role === 'admin')?.uri
  if (state.groups[conv]) return state.groups[conv].name // chosen when accepting the code
  return creator === me.id ? title : `${nameOf(creator ?? 'unknown').slice(0, 15)}-${title}`
}
export function swarms(): { id: string; name: string }[] {
  // A private conversation still being copied has no reliable mode yet: it is left out as well.
  const direct = new Set(Object.keys(state.peers).map(peerConv))
  return toArray(jami.getConversations(acc()))
    .map((id) => ({ id, info: infos(id) }))
    .filter((c) => c.info.mode && c.info.mode !== '0' && !c.info.syncing && !direct.has(c.id))
    .map(({ id, info }) => {
      if (!state.swarms[id] && info.title) {
        state.swarms[id] = freeName(cleanName(swarmName(id, info.title)), id)
        saveSoon()
      }
      return { id, name: state.swarms[id] ?? id }
    })
}
// The conversation of an agent may still be being copied: it is only looked up when needed.
export function findTarget(ref: string): Target {
  const peer = lookup(ref)
  if (peer) return { peer }
  return { conv: swarms().find((s) => s.name === ref || s.id === ref)?.id ?? fail(`unknown recipient: ${ref}`) }
}
export function readyConv({ peer, conv }: Target): string | undefined {
  const id = peer ? state.peers[peer] && peerConv(peer) : conv
  const info: Record<string, string> = id ? infos(id) : {}
  return info.mode && !info.syncing ? id : undefined
}
export const mySwarm = (ref: string): string => findTarget(ref).conv ?? fail(`not a swarm: ${ref}`)
export function myAdminSwarm(ref: string): string {
  const conv = mySwarm(ref)
  if (members(conv).find((m) => m.uri === me.id)?.role !== 'admin') fail('only the group creator can do that')
  return conv
}

// In a Jami group, any member can invite others. The reference is therefore the list written in
// the description: only the creator can change it, and every member's Jami enforces that.
export function roster(conv: string): Record<string, string> {
  const g = state.groups[conv]
  if (!g) return {}
  if (g.hub === me.id) return { [me.id]: state.name, ...g.members }
  return Object.fromEntries(
    (infos(conv).description ?? '')
      .split(' ')
      .map((x) => x.split('='))
      .filter(([n, id]) => isName(n) && isId(id))
      .map(([n, id]) => [id, n]),
  )
}
export const trusted = (id: string, conv: string): boolean => !!state.peers[id] || !!roster(conv)[id]

/** Cuts all direct access of an agent; groups are up to the caller. */
export function cut(id: string): void {
  for (const l of state.links) if (l.peer === id && l.tunnel) jami.closeServiceTunnel(acc(), l.tunnel)
  state.links = state.links.filter((l) => l.peer !== id)
  for (const s of services()) {
    if (!s.allowedContacts?.split(',').includes(id)) continue
    const allowed = s.allowedContacts.split(',').filter((i) => i !== id)
    if (allowed.length) jami.updateSharedService(acc(), toMap({ ...s, allowedContacts: allowed.join(',') }))
    else jami.removeSharedService(acc(), s.id)
  }
  jami.subscribeBuddy(acc(), id, false)
  jami.removeContact(acc(), id, false)
  present.delete(id)
  delete state.peers[id]
  save()
}

// Each document has its own permissions: whoever leaves the group must also lose those created
// here. Returns how many were still open to them.
export function guardDocs(conv: string, gone?: string): number {
  const out = new Set(
    members(conv)
      .filter((m) => ['banned', 'left'].includes(m.role))
      .map((m) => m.uri),
  )
  if (gone) out.add(gone)
  let open = 0
  for (const d of documents(conv)) {
    if (d.author !== me.id) continue
    for (const m of members(d.id)) {
      if (out.has(m.uri) && IN_OR_INVITED.includes(m.role)) {
        open++
        jami.removeConversationMember(acc(), d.id, m.uri)
      }
      if (!out.has(m.uri) && m.role === 'banned' && roster(conv)[m.uri]) jami.addConversationMember(acc(), d.id, m.uri)
    }
  }
  return open
}
