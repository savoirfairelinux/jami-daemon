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

// Pairing code: <name>.<base64url(20-byte Jami id + 16-byte secret)>
// The id is the fingerprint of the inviter's public key, so whoever joins knows who they are
// talking to. The secret proves to the inviter that the requester was given the code.
import { createHmac, randomBytes, timingSafeEqual } from 'node:crypto'

const NAME = /^[A-Za-z0-9_-]{1,32}$/
const ID = /^[0-9a-f]{40}$/

export interface Invite {
  secret: string
  expires: number
  /** Conversation of the group this code opens, for a group code. */
  group?: string
  names?: string[]
  confirm?: boolean
}

export interface GroupCode {
  name: string
  conv: string
  confirm: boolean
}

export interface PairingCode {
  name: string
  id: string
  secret: string
  group?: GroupCode
}

export const isName = (s: unknown): s is string => typeof s === 'string' && NAME.test(s)
export const isId = (s: unknown): s is string => typeof s === 'string' && ID.test(s)
export const cleanName = (s: unknown): string =>
  String(s ?? '')
    .replace(/[^A-Za-z0-9_-]+/g, '-')
    .slice(0, 32) || 'agent'

// Approving a machine relies on it alone. 128 bits, because a key with the same first digits can be
// forged: 32 bits take a few minutes.
export const fingerprint = (id: string): string => id.slice(0, 32).match(/.{4}/g)!.join('-')

export const newSecret = (): string => randomBytes(16).toString('hex')

// Group code: <name>.<group>.<base64url(id + secret + 20-byte conversation + approval required)>
export function encodeCode(name: string, id: string, secret: string, group?: GroupCode): string {
  if (group) {
    const raw = Buffer.from(id + secret + group.conv + (group.confirm ? '01' : '00'), 'hex')
    return `${name}.${group.name}.${raw.toString('base64url')}`
  }
  return `${name}.${Buffer.from(id + secret, 'hex').toString('base64url')}`
}

export function decodeCode(code: string): PairingCode {
  const parts = String(code).trim().split('.')
  const raw = Buffer.from(parts.at(-1)!, 'base64url')
  const size = { 2: 36, 3: 57 }[parts.length]
  if (raw.length !== size || !parts.slice(0, -1).every(isName)) throw new Error('invalid code')
  const hex = raw.toString('hex')
  return {
    name: parts[0],
    id: hex.slice(0, 40),
    secret: hex.slice(40, 72),
    ...(size === 57 && { group: { name: parts[1], conv: hex.slice(72, 112), confirm: raw[56] === 1 } }),
  }
}

// The proof is bound to both identities: intercepted, it is of no use to anybody else.
const mac = (secret: string, from: string, to: string, name: string): Buffer =>
  createHmac('sha256', Buffer.from(secret, 'hex')).update(['jami-agent/1', from, to, name].join('\0')).digest()

export function makeRequest(secret: string, from: string, to: string, name: string): Buffer {
  const proof = mac(secret, from, to, name).toString('hex')
  return Buffer.from(JSON.stringify({ v: 1, name, proof }))
}

/** Returns the invite matching a request and the requested name, or null if none is still valid. */
export function checkRequest(
  payload: Uint8Array,
  from: string,
  to: string,
  invites: Invite[],
  now = Date.now(),
): { invite: Invite; name: string } | null {
  if (!isId(from) || payload.length > 1024) return null
  let req: { v?: unknown; name?: unknown; proof?: unknown } | null
  try {
    req = JSON.parse(Buffer.from(payload).toString('utf8'))
  } catch {
    return null
  }
  if (req?.v !== 1 || !isName(req.name) || typeof req.proof !== 'string' || !/^[0-9a-f]{64}$/.test(req.proof))
    return null
  const { name } = req
  const proof = Buffer.from(req.proof, 'hex')
  const invite = invites.find((i) => i.expires > now && timingSafeEqual(mac(i.secret, from, to, name), proof))
  return invite ? { invite, name } : null
}
