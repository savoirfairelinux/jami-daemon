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

// Files exchanged in conversations.
import { existsSync, readdirSync, statSync } from 'node:fs'
import { basename, join } from 'node:path'

import { acc, jami } from './bridge.js'
import { refuse } from './groups.js'
import { wakeReaders } from './messages.js'
import { every, FILES, safely, save, saveSoon, type SharedFile, state } from './state.js'
import { pump } from './wakeup.js'

const AUTO_FILE = 100 * 1024 * 1024 // beyond that, the agent must ask for the file with get-file
const AUTO_TOTAL = 2 * 1024 ** 3
const FILE_WAIT = 2 * 60_000 // a slow file must not hide its message any longer
export const TRANSFER_DONE = 6

/** Last final transfer code received for each message. */
export const fileEvents = new Map<string, number>()

// Systems limit names to 255 bytes, and the id of the message is added in front.
function lastBytes(name: string, max: number): string {
  const chars = [...name]
  while (Buffer.byteLength(chars.join('')) > max) chars.shift()
  return chars.join('')
}
export const safeName = (s: string): string =>
  lastBytes(
    basename(String(s).replaceAll('\\', '/'))
      // eslint-disable-next-line no-control-regex
      .replace(/[\u0000-\u001f\u007f-\u009f\u2028\u2029]/g, '')
      .replace(/^\.+/, '')
      .slice(-120),
    200,
  ) || 'file'

export function addFile(id: string, conv: string, body: Record<string, string>): SharedFile {
  const name = safeName(body.displayName)
  const path = join(FILES, `${id.slice(0, 12)}-${name}`)
  state.files[id] = { conv, fileId: body.fileId, name, size: Number(body.totalSize) || 0, path }
  const ids = Object.keys(state.files)
  if (ids.length > 2000) for (const old of ids.slice(0, 500)) delete state.files[old]
  return state.files[id]
}
export function fetchFile(id: string, f: SharedFile): void {
  f.fetching = true
  jami.downloadFile(acc(), f.conv, id, f.fileId, f.path)
}

export function fileReady(id: string): void {
  const f = state.files[id]
  if (!existsSync(f.path)) return
  Object.assign(f, { done: true, fetching: false })
  const item = state.inbox.find((i) => i.id === id)
  // Two more seconds: the message that goes with the file arrives right after it.
  if (item) Object.assign(item, { loading: false, next: Date.now() + 2000 })
  setTimeout(() => {
    wakeReaders()
    void safely(pump)()
  }, 2100)
  save()
  wakeReaders()
  setImmediate(safely(pump))
}
const sizeOf = (name: string) => statSync(join(FILES, name), { throwIfNoEntry: false })?.size ?? 0
export function autoFetch(f: SharedFile): boolean {
  // The directory itself is measured: the oldest files are still there but no longer in the list.
  const stored = readdirSync(FILES).reduce((n, x) => n + sizeOf(x), 0)
  const coming = Object.values(state.files).reduce((n, x) => (x.auto && !x.done ? n + x.size : n), 0)
  return f.size > 0 && f.size <= AUTO_FILE && stored + coming + f.size <= AUTO_TOTAL
}
// Jami only compares the size with the announced one at the end: a modified peer could fill the disk.
function oversized(f: SharedFile): boolean {
  const partial = readdirSync(FILES).find((n) => n.startsWith('.jami-') && n.includes(f.fileId))
  return !!partial && sizeOf(partial) > f.size + 65536
}
// Whether or not the message is still in the inbox, and for get-file as well.
function stopOversized() {
  for (const [id, f] of Object.entries(state.files)) {
    if (!f.fetching || f.done || !oversized(f)) continue
    jami.cancelDataTransfer(acc(), f.conv, f.fileId)
    Object.assign(f, { auto: false, fetching: false, refused: true })
    const item = state.inbox.find((i) => i.id === id)
    if (item) {
      item.loading = false
      refuse(item.author, item.from, 'file larger than announced')
    }
    save()
  }
}
export function keepFetching(): void {
  stopOversized()
  for (const i of state.inbox) {
    const f = i.file && state.files[i.id]
    if (i.loading && Date.now() - i.got > FILE_WAIT) {
      i.loading = false
      saveSoon()
      setImmediate(safely(pump))
    }
    if (!f || !f.auto || f.done) continue
    if (every(`file ${i.id}`, 30_000)) fetchFile(i.id, f)
  }
}
