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

// Local TCP services shared with other agents, and tunnels to theirs.
import { createServer } from 'node:net'

import { acc, jami, once, present, toObjects } from './bridge.js'
import { fail, type Link, log, message, save, sleep, state } from './state.js'

const REASONS: Record<number, string> = { 1: 'offline', 2: 'unable to connect', 3: 'no answer', 4: 'internal error' }

export interface PeerService {
  id: string
  name: string
  device: string
  available: boolean
}

export const services = (): Record<string, string>[] => toObjects(jami.getSharedServices(acc()))

async function queryServices(id: string) {
  let req: number | undefined
  const answer = once(
    'PeerServicesReceived',
    (r, a, peer, status, json) => (a === acc() && peer === id && r === req ? { status, json } : undefined),
    30_000,
    'timed out',
  )
  req = jami.queryPeerServices(acc(), id)
  return answer
}
// Jami also answers "offline" when the agent is there but shows us nothing: presence settles it.
// Several attempts are made, because connecting and receiving the list take a few seconds.
export async function peerServices(id: string): Promise<PeerService[]> {
  let onlineTries = 0
  for (const end = Date.now() + 30_000; ;) {
    const { status, json } = await queryServices(id)
    if (status === 0) return JSON.parse(json)
    if (status === 1 && present.has(id) && ++onlineTries > 4) return []
    if (Date.now() > end || !state.peers[id]) fail(`agent unreachable (${REASONS[status] ?? status})`)
    await sleep(1000)
  }
}

// Jami silently falls back to ::1 when 127.0.0.1:port is taken: without this check, we would give
// the address of somebody else's program. Returns the port, chosen here if 0 was asked.
const freePort = (wanted: number) =>
  new Promise<number>((resolve, reject) => {
    const probe = createServer()
    probe.once('error', () => reject(new Error(`local port ${wanted} already in use`)))
    probe.listen(wanted, '127.0.0.1', () => {
      const address = probe.address()
      probe.close(() => resolve(typeof address === 'object' && address ? address.port : wanted))
    })
  })
export async function openLink(link: Link): Promise<void> {
  link.port = await freePort(link.port)
  const opened = once(
    'ServiceTunnelOpened',
    (_a, t) => t === link.tunnel || undefined,
    10_000,
    `unable to open local port ${link.port}`,
  )
  link.tunnel = jami.openServiceTunnel(acc(), link.peer, link.device, link.serviceId, link.service, link.port)
  await opened
  save()
}
export function keepOpen(link: Link): void {
  if (!state.links.includes(link)) return
  openLink(link).catch((e) => {
    log('tunnel', link.service, message(e))
    setTimeout(keepOpen, 5000, link)
  })
}
export function parsePort(v: unknown, zero = false): number {
  const n = Number(v)
  return Number.isInteger(n) && n <= 65535 && n >= (zero ? 0 : 1) ? n : fail(`invalid port: ${v}`)
}
