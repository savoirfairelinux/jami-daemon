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

// Shared documents: Jami carries and merges Yjs updates without knowing what they contain.
import { mkdirSync, readdirSync, readFileSync, renameSync, rmSync, writeFileSync } from 'node:fs'
import { join } from 'node:path'
import { setTimeout as sleep } from 'node:timers/promises'

import * as Y from 'yjs'

import { type JamiSwig, vectMapToRecordArray } from '../index.js'

const FIELD = 'content' // same field as the editor of the Jami application
const splitsPair = (s: string, i: number) =>
  i > 0 && i < s.length && /[\uD800-\uDBFF]/.test(s[i - 1]) && /[\uDC00-\uDFFF]/.test(s[i])

export interface Change {
  at: number
  remove?: number
  insert?: string
}

// Smallest change leading from one text to the other: what others wrote elsewhere survives.
export function diff(before: string, after: string): Required<Change> {
  const max = Math.min(before.length, after.length)
  let start = 0
  while (start < max && before[start] === after[start]) start++
  if (splitsPair(before, start) || splitsPair(after, start)) start--
  let end = 0
  while (end < max - start && before.at(-1 - end) === after.at(-1 - end)) end++
  if (splitsPair(before, before.length - end) || splitsPair(after, after.length - end)) end--
  return { at: start, remove: before.length - end - start, insert: after.slice(start, after.length - end) }
}

export function locate(text: string, old: string): number {
  const at = old ? text.indexOf(old) : -1
  if (at < 0) throw new Error('passage not found: read the document again, it may have changed')
  if (text.indexOf(old, at + 1) >= 0) throw new Error('passage found several times: give more context')
  return at
}

export interface OpenDocument {
  text(): string
  change(change: Change): void
}

// Jami only writes a document to disk after 10 s without changes: until then, a crash would lose
// the edit. A copy is therefore kept in `dir`, and given back to Jami on restart.
export function createDocs(jami: JamiSwig, acc: () => string, dir: string) {
  const opened = new Map<string, Y.Doc>()
  const timers = new Map<string, ReturnType<typeof setTimeout>>()
  const touched = new Map<string, { conv: string; id: string; at: number }>() // last edit made here
  const key = (conv: string, id: string) => `${conv}-${id}`
  const split = (k: string) => k.split('-') as [conv: string, id: string]
  const file = (k: string) => join(dir, k)

  // By then, Jami has had plenty of time to write the document.
  function settle(k: string) {
    clearTimeout(timers.get(k))
    timers.set(k, setTimeout(() => rmSync(file(k), { force: true }), 60_000).unref())
  }

  function persist(k: string, doc: Y.Doc) {
    mkdirSync(dir, { recursive: true, mode: 0o700 })
    writeFileSync(file(k) + '.tmp', Y.encodeStateAsUpdate(doc), { mode: 0o600 })
    renameSync(file(k) + '.tmp', file(k))
    settle(k)
  }

  const stored = (conv: string, id: string) =>
    vectMapToRecordArray(jami.getCollaborativeDocuments(acc(), conv)).some(
      (d) => d.id === id && d.storedLocally === 'true',
    )

  async function load(conv: string, id: string): Promise<Y.Doc> {
    const k = key(conv, id)
    // Opening a document asks for its copy. Until it is there, Jami answers with a valid but empty
    // document, which must not be mistaken for its content.
    jami.openCollaborativeDocument(acc(), conv, id)
    for (const end = Date.now() + 20_000; !stored(conv, id); await sleep(500)) {
      if (Date.now() > end)
        throw new Error('document announced but not received yet: an agent that has it must be online')
      jami.openCollaborativeDocument(acc(), conv, id)
    }
    const bytes = jami.openCollaborativeDocument(acc(), conv, id)
    const concurrent = opened.get(k)
    if (concurrent) return concurrent
    const doc = new Y.Doc()
    opened.set(k, doc)
    doc.on('update', (update: Uint8Array, origin: unknown) => {
      if (origin !== 'jami') jami.applyCollaborativeUpdate(acc(), conv, id, update)
    })
    Y.applyUpdate(doc, bytes, 'jami')
    let saved: Buffer | undefined
    try {
      saved = readFileSync(file(k))
    } catch {
      // No pending edit.
    }
    if (saved) {
      Y.applyUpdate(doc, saved, 'restore')
      settle(k)
    }
    await sleep(1500) // time for the others to send what we are missing
    return doc
  }

  function flush(conv: string, id: string) {
    jami.closeCollaborativeDocument(acc(), conv, id)
    jami.openCollaborativeDocument(acc(), conv, id)
  }

  async function open(conv: string, id: string): Promise<OpenDocument> {
    const k = key(conv, id)
    const doc = opened.get(k) ?? (await load(conv, id))
    const bytes = jami.collaborativeDocumentState(acc(), conv, id)
    if (bytes.length) Y.applyUpdate(doc, bytes, 'jami')
    const content = doc.getText(FIELD)
    return {
      text: () => content.toString(),
      change({ at, remove = 0, insert = '' }) {
        doc.transact(() => {
          // Insert first: otherwise the new text would land after what somebody else adds meanwhile.
          if (insert) content.insert(at, insert)
          if (remove) content.delete(at + insert.length, remove)
        })
        persist(k, doc)
        touched.set(k, { conv, id, at: Date.now() })
      },
    }
  }

  return {
    open,
    flush,
    async restore() {
      let names: string[] = []
      try {
        names = readdirSync(dir).filter((n) => !n.endsWith('.tmp'))
      } catch {
        // No document was ever edited here.
      }
      for (const k of names) await open(...split(k)).catch(() => {})
    },
    update(conv: string, id: string, bytes: Uint8Array) {
      const doc = opened.get(key(conv, id))
      if (doc) Y.applyUpdate(doc, bytes, 'jami')
    },
    reconnect(conv: string) {
      for (const k of opened.keys()) if (k.startsWith(`${conv}-`)) flush(...split(k))
    },
    recent: (ms: number) => [...touched.values()].filter((t) => Date.now() - t.at < ms),
    forget(conv: string, id: string) {
      opened.delete(key(conv, id))
      rmSync(file(key(conv, id)), { force: true })
    },
  }
}
