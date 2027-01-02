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
import assert from 'node:assert/strict'
import { test } from 'node:test'
import { diff, locate } from '../../dist/agent/docs.js'
import { decodeCode, encodeCode } from '../../dist/agent/pairing.js'

const apply = (s, d) => s.slice(0, d.at) + d.insert + s.slice(d.at + d.remove)
test('diff: always leads to the right text, without splitting an emoji', () => {
  for (const [a, b] of [
    ['', 'x'],
    ['x', ''],
    ['abc', 'abc'],
    ['aaa', 'aa'],
    ['a😀b', 'a😁b'],
    ['😀', '😀😀'],
    ['one two', 'one three two'],
  ]) {
    const d = diff(a, b)
    assert.equal(apply(a, d), b)
    assert.ok(d.insert.isWellFormed())
  }
})
test('edit: refuses a missing or ambiguous passage', () => {
  assert.equal(locate('one two', 'two'), 4)
  assert.throws(() => locate('one', 'two'), /not found/)
  assert.throws(() => locate('one one', 'one'), /several/)
  assert.throws(() => locate('one', ''), /not found/)
})
test('group code: round trip, and damaged code refused', () => {
  const [id, secret, conv] = ['ab'.repeat(20), 'cd'.repeat(16), 'ef'.repeat(20)]
  const code = encodeCode('m1', id, secret, { name: 'team', conv, confirm: true })
  assert.deepEqual(decodeCode(code), { name: 'm1', id, secret, group: { name: 'team', conv, confirm: true } })
  assert.throws(() => decodeCode(code.slice(0, -4)), /invalid/)
  assert.throws(() => decodeCode(code.replace('.team', '')), /invalid/)
})
