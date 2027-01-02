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

// Typed access to the native addon: signals, conversions, own identity.
import { join } from 'node:path'

import {
  type Blob,
  JamiSignal,
  loadNativeModule,
  type StringMap,
  stringMapToRecord,
  stringVectToArray,
  vectMapToRecordArray,
} from '../index.js'
import { createDocs } from './docs.js'
import { HOME, log, message, state } from './state.js'

export interface SwarmMessage {
  id: string
  type: string
  body: Record<string, string>
  reactions?: Record<string, string>[]
  editions?: Record<string, string>[]
  status?: Record<string, number>
}

/** Arguments of the signals the agent listens to. */
export interface SignalArgs {
  RegistrationStateChanged: [account: string, state: string]
  IncomingTrustRequest: [account: string, conv: string, from: string, payload: Uint8Array]
  ConversationRequestReceived: [account: string, conv: string, metadata: Record<string, string>]
  AccountMessageStatusChanged: [account: string, messageId: string, peer: string, status: number]
  ContactAdded: [account: string, id: string, confirmed: boolean]
  ConversationMemberEvent: [account: string, conv: string, member: string, event: number]
  DataTransferEvent: [account: string, conv: string, messageId: string, fileId: string, code: number]
  SwarmMessageUpdated: [account: string, conv: string, message: SwarmMessage]
  SwarmMessageReceived: [account: string, conv: string, message: SwarmMessage]
  SwarmLoaded: [request: number, account: string, conv: string, messages: SwarmMessage[]]
  MessagesFound: [request: number, account: string, conv: string, messages: Record<string, string>[]]
  CollaborativeDocumentUpdate: [account: string, conv: string, document: string, bytes: Uint8Array]
  CollaborativeDocumentRemoved: [account: string, conv: string, document: string]
  ConversationReady: [account: string, conv: string]
  NewBuddyNotification: [account: string, id: string, status: number]
  PeerServicesReceived: [request: number, account: string, peer: string, status: number, services: string]
  ServiceTunnelOpened: [account: string, tunnel: string, port: number]
  ServiceTunnelClosed: [account: string, tunnel: string, reason: string]
}
export type Signal = keyof SignalArgs & `${JamiSignal}`
export type Handlers = { [S in Signal]?: (...args: SignalArgs[S]) => void }

export const jami = loadNativeModule()
/** Last argument of sendMessage(). */
export enum SendFlag {
  Text = 0,
  Edit = 1,
  Reaction = 2,
}
export const acc = (): string => state.account
/** Own Jami id, and whether the account is registered on the network. */
export const me = { id: '', online: false }
/** Peers currently connected. */
export const present = new Set<string>()
export const docs = createDocs(jami, acc, join(HOME, 'docs'))

interface Waiter {
  signal: Signal
  /** Returns true once the awaited signal was recognised. */
  offer(args: unknown[]): boolean
}
const waiters = new Set<Waiter>()

/** Waits for a signal; `match` returns something other than undefined when it is the right one. */
export function once<S extends Signal, T>(
  signal: S,
  match: (...args: SignalArgs[S]) => T | undefined,
  ms: number,
  error: string,
): Promise<T> {
  const found = new Promise<T>((resolve, reject) => {
    const waiter: Waiter = {
      signal,
      offer(args) {
        const v = match(...(args as SignalArgs[S]))
        if (v === undefined) return false
        clearTimeout(timer)
        waiters.delete(waiter)
        resolve(v)
        return true
      },
    }
    const timer = setTimeout(() => {
      waiters.delete(waiter)
      reject(new Error(error))
    }, ms)
    waiters.add(waiter)
  })
  // If the caller fails before awaiting it, the timeout must not stop the process.
  found.catch(() => {})
  return found
}

/** Callbacks for init(). */
export function callbacks(handlers: Handlers): Record<string, (...args: unknown[]) => void> {
  function dispatch(name: JamiSignal, args: unknown[]) {
    try {
      ;(handlers[name as Signal] as ((...a: unknown[]) => void) | undefined)?.(...args)
      for (const w of [...waiters]) if (w.signal === name) w.offer(args)
    } catch (e) {
      log('error', name, message(e))
    }
  }
  // setImmediate is required: the addon calls these functions without draining Node's promise
  // queue, and an `await` would stay blocked until the next event.
  return Object.fromEntries(
    Object.values(JamiSignal).map((name) => [name, (...args) => void setImmediate(dispatch, name, args)]),
  )
}

export function toMap(obj: Record<string, unknown>): StringMap {
  const m = new jami.StringMap()
  for (const [k, v] of Object.entries(obj)) m.set(k, String(v))
  return m
}
export function toBlob(bytes: Uint8Array): Blob {
  const b = new jami.Blob()
  for (const byte of bytes) b.add(byte)
  return b
}
export { stringVectToArray as toArray, stringMapToRecord as toObj, vectMapToRecordArray as toObjects }
