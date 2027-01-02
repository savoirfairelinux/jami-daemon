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
// End to end, with four disposable agents: node test/agent/e2e.js
import assert from 'node:assert/strict'
import { execFileSync } from 'node:child_process'
import { statSync, writeFileSync } from 'node:fs'
import { createServer } from 'node:http'
import { createServer as tcp } from 'node:net'
import { join } from 'node:path'

import { bad, e2e, good, pair, sleep, step, until } from './common.js'

const get = (address) => fetch(`http://${address}/`, { signal: AbortSignal.timeout(8000) }).then((r) => r.text())

const web = createServer((_, res) => res.end('hello from the service')).listen(0, '127.0.0.1')
await e2e(async ({ root, agent, crash }) => {
  const [alice, bob, carol, dave] = ['alice', 'bob', 'carol', 'dave'].map((name) => agent(name))
  const port = String(await new Promise((r) => web.on('listening', () => r(web.address().port))))
  await step('start of three agents', () => Promise.all([alice, bob, carol].map((a) => good(a('status')))))
  await step('private files (0600 / 0700)', () => {
    const mode = (f) => statSync(join(root, 'alice', f)).mode & 0o777
    assert.deepEqual(
      ['', 'state.json', 'sock', 'log'].map(mode).map((m) => m & 0o077),
      [0, 0, 0, 0],
    )
  })
  const used = await good(alice('invite'))
  await step('pairing with a code', () => good(bob('join', used)))
  const replay = bad(dave('join', used), /no answer/) // in parallel: waits for 60 s
  replay.catch(() => {}) // checked in the last step
  await step('message both ways', async () => {
    await good(alice('send', 'bob', 'welcome')) // the inviter writes at once, while the copy is ongoing
    assert.equal(JSON.parse(await good(bob('recv', '--ack', '--wait', '30'))).text, 'welcome')
    await good(bob('send', 'alice', 'ping'))
    const m = JSON.parse(await good(alice('recv', '--ack', '--wait', '30')))
    assert.deepEqual([m.from, m.text, m.swarm], ['bob', 'ping', undefined])
    await good(alice('send', 'bob', 'pong'))
    assert.equal(JSON.parse(await good(bob('recv', '--ack', '--wait', '30'))).text, 'pong')
  })
  await step('bob paired with carol', () => pair(bob, carol))
  await step('extra argument and taken name refused', async () => {
    await bad(bob('expose', port, 'web', 'alice'), /arguments/)
    await bad(bob('swarm', 'alice', 'carol'), /already taken/)
  })
  await good(bob('expose', port, 'web', '--to', 'alice'))
  await step('service visible to alice, invisible to carol', async () => {
    assert.match(await good(alice('services', 'bob')), /web/)
    assert.equal(await good(carol('services', 'bob')), '[]')
    await bad(carol('connect', 'bob/web'), /does not expose/)
  })
  await step('local port in use refused', async () => {
    const other = tcp().listen(0, '127.0.0.1')
    await new Promise((r) => other.on('listening', r))
    await bad(alice('connect', 'bob/web', '--port', String(other.address().port)), /already in use/)
    other.close()
  })
  const address = await good(alice('connect', 'bob/web'))
  await step('access to the service through the tunnel', async () =>
    assert.equal(await until(() => get(address)), 'hello from the service'),
  )
  await step('swarm of three', async () => {
    await good(bob('swarm', 'project', 'alice', 'carol'))
    await good(bob('send', 'project', 'hi'))
    for (const r of await Promise.all([alice, carol].map((a) => good(a('recv', '--ack', '--wait', '40'))))) {
      const m = JSON.parse(r)
      assert.deepEqual([m.from, m.swarm, m.text], ['bob', 'bob-project', 'hi'])
    }
  })
  await step('a group cannot take the name of another agent', async () => {
    await good(bob('swarm', 'dave', 'carol'))
    await until(async () => {
      const names = JSON.parse(await good(carol('status'))).swarms.map((s) => s.name)
      assert.ok(names.includes('bob-dave') && !names.includes('dave'), names.join())
    })
  })
  await step('answering a message does not discard a file still on its way', async () => {
    const big = join(root, 'big.bin')
    writeFileSync(big, Buffer.alloc(95_000_000, 1))
    await good(bob('send-file', 'carol', big))
    await good(bob('send', 'carol', 'see the file above'))
    const seen = []
    for (const end = Date.now() + 90_000; Date.now() < end && !seen.some((m) => m.file);) {
      for (const line of (await good(carol('recv', '--wait', '10'))).split('\n').filter(Boolean)) {
        const m = JSON.parse(line)
        seen.push(m)
        if (m.text) await good(carol('reply', m.id, 'thanks'))
      }
    }
    assert.ok(
      seen.some((m) => m.file?.name === 'big.bin'),
      JSON.stringify(seen),
    )
    await good(carol('ack', 'all'))
    await good(bob('recv', '--wait', '30', '--ack'))
  })
  await step('restart: message received offline and tunnel restored', async () => {
    await good(alice('stop'))
    await good(bob('send', 'alice', 'while you were away'))
    await sleep(1000)
    assert.match(await good(alice('recv', '--ack', '--wait', '40')), /while you were away/)
    assert.equal(await until(() => get(address)), 'hello from the service')
  })
  await step('crash: two simultaneous commands, a single daemon', async () => {
    const holders = () =>
      new Set(
        execFileSync('lsof', ['-t', join(root, 'carol', 'lock')])
          .toString()
          .trim()
          .split('\n'),
      )
    crash('carol')
    const two = await Promise.all([carol('status'), carol('status')])
    for (const r of two) assert.ok(r.ok, r.err)
    await until(() => assert.equal(holders().size, 1), 15_000)
  })
  await step('removed agent: no access left', async () => {
    assert.match(await good(bob('unpair', 'alice')), /project/)
    await sleep(2000)
    await good(bob('send', 'project', 'without alice'))
    assert.match(await good(carol('recv', '--ack', '--wait', '30')), /without alice/)
    assert.equal(await good(alice('recv', '--ack', '--wait', '4')), '')
    await assert.rejects(get(address))
    // Jami may keep the service name in alice's cache: only the actual access matters.
    const again = await alice('connect', 'bob/web')
    if (again.ok) await assert.rejects(get(again.out))
  })
  await step('agent removed, then paired again', async () => {
    await good(alice('unpair', 'bob'))
    await pair(bob, alice)
    await good(bob('send', 'alice', 'back again'))
    assert.match(await good(alice('recv', '--ack', '--wait', '40')), /back again/)
  })
  await step('used code refused to a fourth agent', () => replay)
})
web.close()
