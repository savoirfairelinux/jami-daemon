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
import test from 'node:test'
import assert from 'node:assert/strict'
import { checkRequest, decodeCode, encodeCode, fingerprint, makeRequest, newSecret } from '../../dist/agent/pairing.js'

const A = 'a'.repeat(40),
  B = 'b'.repeat(40),
  C = 'c'.repeat(40)
const secret = newSecret()
const invites = [{ secret, expires: 1000 }]
const req = makeRequest(secret, B, A, 'bob')

test('the code makes a round trip', () => {
  assert.deepEqual(decodeCode(encodeCode('alice', A, secret)), { name: 'alice', id: A, secret })
})
test('the fingerprint covers 128 bits: fewer can be forged', () => {
  const id = '0123456789abcdef0123456789abcdef01234567'
  assert.equal(fingerprint(id), '0123-4567-89ab-cdef-0123-4567-89ab-cdef')
})
test('damaged codes are refused', () => {
  for (const c of [
    '',
    'alice',
    'alice.',
    'a b.xx',
    encodeCode('alice', A, secret).slice(0, -2),
    encodeCode('alice', A, secret) + '.x',
  ])
    assert.throws(() => decodeCode(c), /invalid/)
})
test('the right proof is accepted', () => assert.equal(checkRequest(req, B, A, invites, 1).name, 'bob'))
test('a proof replayed by somebody else is refused', () => assert.equal(checkRequest(req, C, A, invites, 1), null))
test('a proof meant for somebody else is refused', () => assert.equal(checkRequest(req, B, C, invites, 1), null))
test('a modified name is refused', () => {
  const forged = Buffer.from(req.toString().replace('bob', 'eve'))
  assert.equal(checkRequest(forged, B, A, invites, 1), null)
})
test('an expired, used or wrong code is refused', () => {
  assert.equal(checkRequest(req, B, A, invites, 1001), null)
  assert.equal(checkRequest(req, B, A, [], 1), null)
  assert.equal(checkRequest(makeRequest(newSecret(), B, A, 'bob'), B, A, invites, 1), null)
})
test('arbitrary content does not crash anything', () => {
  for (const p of ['', 'null', '[]', '{"v":1}', 'BEGIN:VCARD', 'x'.repeat(5000)])
    assert.equal(checkRequest(Buffer.from(p), B, A, invites, 1), null)
})
