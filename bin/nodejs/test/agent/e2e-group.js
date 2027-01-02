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
// Several machines linked by a single code, a thief, files and documents: node test/agent/e2e-group.js
import assert from 'node:assert/strict'
import { createHash, randomBytes } from 'node:crypto'
import { readFileSync, rmSync, writeFileSync } from 'node:fs'
import { join } from 'node:path'

import { bad, e2e, good, sleep, step, until } from './common.js'

const lines = (s) =>
  s
    .split('\n')
    .filter(Boolean)
    .map((l) => JSON.parse(l))
const status = async (a) => JSON.parse(await good(a('status')))
const sha = (b) => createHash('sha256').update(b).digest('hex')
const late = []
const ROGUE = { NODE_OPTIONS: `--import ${new URL('./rogue.js', import.meta.url)}` }
await e2e(async ({ root, agent, crash, raw }) => {
  const [m1, m2, m3, thief, m4] = ['m1', 'm2', 'm3', 'thief', 'm4'].map((n) =>
    agent(n, { JAMI_AGENT_NAME: `init-${n}`, ...(n === 'm2' && ROGUE) }),
  )
  await step('start', () => Promise.all([m1, m2, m3, thief, m4].map((a) => good(a('status')))))
  await good(m1('join', 'x.y', '--name', 'm1')).catch(() => {}) // invalid code: must not change anything
  assert.equal((await status(m1)).name, 'init-m1')
  const code = await good(m1('invite', '--group', 'team', 'm2', 'm3'))
  const ids = Object.fromEntries(
    await Promise.all(Object.entries({ m2, m3, m4, thief }).map(async ([n, a]) => [n, (await status(a)).check])),
  )
  const waitingFor = async (n) =>
    until(async () =>
      assert.ok(
        (await status(m1)).to_confirm?.some((w) => w.check === ids[n]),
        n,
      ),
    )
  const theft = [bad(thief('join', code, '--name', 'm2'), /stopped|refused/)]
  theft[0].catch(() => {})
  await step('the thief has the code AND the right name, and comes first: it waits outside', async () => {
    await waitingFor('thief')
    assert.equal(JSON.parse(await good(m1('members', 'team'))).length, 1)
    await bad(m1('approve', 'm2'), /fingerprint required/)
  })
  theft.push(bad(m4('join', code, '--name', 'm9'), /stopped|refused/))
  theft[1].catch(() => {})
  await step('a single code: m2 and m3 enter once their fingerprint is approved', async () => {
    const joins = [m2, m3].map((a, i) => good(a('join', code, '--name', `m${i + 2}`)))
    for (const j of joins) j.catch(() => {})
    for (const n of ['m2', 'm3']) {
      await waitingFor(n)
      await good(m1('approve', n, ids[n]))
    }
    await Promise.all(joins)
    await bad(m1('approve', 'm2', ids.thief), /already joined/)
    await good(m1('deny', 'm2', ids.thief))
  })
  await step('m2 and m3 pair on their own, with their real names', () =>
    until(async () => {
      for (const [a, others] of [
        [m1, ['m2', 'm3']],
        [m2, ['init-m1', 'm3']],
        [m3, ['init-m1', 'm2']],
      ]) {
        const s = await status(a)
        assert.deepEqual(s.peers.map((p) => p.name).sort(), others)
        assert.ok(
          s.peers.every((p) => p.online && !p.pending),
          JSON.stringify(s.peers),
        )
      }
    }, 90_000),
  )
  const src = join(root, 'plan é.bin')
  const data = randomBytes(5_000_000)
  writeFileSync(src, data)
  let fileId
  await step('5 MB file sent to the group, original deleted at once', async () => {
    fileId = JSON.parse(await good(m2('send-file', 'team', src))).sent
    rmSync(src)
    for (const a of [m1, m3]) {
      const [m] = lines(await good(a('recv', '--wait', '60', '--ack')))
      assert.equal(m.from, 'm2')
      assert.equal(sha(readFileSync(m.file.path)), sha(data))
    }
    await good(m3('get-file', fileId, join(root, 'copy')))
    await bad(m3('get-file', fileId, join(root, 'copy')), /EEXIST|exist/)
    for (const wait of ['soon', '-1']) {
      await bad(m3('get-file', fileId, `--wait=${wait}`), /number of seconds/)
      await bad(m3('recv', `--wait=${wait}`), /number of seconds/)
    }
  })
  await step('private message between m2 and m3', async () => {
    await good(m2('send', 'm3', 'direct'))
    assert.equal(lines(await good(m3('recv', '--wait', '40', '--ack')))[0].text, 'direct')
  })
  await step('document written by three agents at the same time', async () => {
    await good(m1('doc', 'new', 'team/plan', 'Title'))
    for (const a of [m2, m3]) await until(async () => assert.equal(await good(a('doc', 'read', 'team/plan')), 'Title'))
    await Promise.all(
      [
        m1('doc', 'append', 'team/plan', 'line one'),
        m2('doc', 'append', 'team/plan', 'line two é😀'),
        m3('doc', 'edit', 'team/plan', 'Title', 'Big title'),
      ].map(good),
    )
    await until(async () => {
      const all = await Promise.all([m1, m2, m3].map((a) => good(a('doc', 'read', 'team/plan'))))
      assert.ok(
        all.every((t) => t === all[0]),
        JSON.stringify(all),
      )
      assert.ok(all[0].startsWith('Big title\n'), all[0])
      for (const part of ['Big title', 'line one', 'line two é😀']) assert.ok(all[0].includes(part), all[0])
    })
    await good(m2('doc', 'append', 'team/plan', 'just before the crash'))
    crash('m2')
    assert.match(await good(m2('doc', 'read', 'team/plan')), /just before the crash/)
    await until(async () => {
      for (const a of [m1, m2, m3])
        assert.match(await good(a('doc', 'read', 'team/plan')), /Big title[^]*just before the crash/)
    })
  })
  await step('wake-up with a file: the agent gets the message and the path of the file', async () => {
    await good(
      m3(
        'wake',
        'exec',
        '--',
        process.execPath,
        '-e',
        `
      const fs = require('fs'); const l = fs.readFileSync(0, 'utf8').trim().split('\\n').map(JSON.parse)
      console.log('read ' + fs.readFileSync(l.find(m => m.file).file.path, 'utf8'))`,
      ),
    )
    writeFileSync(src, 'the plan')
    await good(m1('send-file', 'team', src, '@m3 read this file'))
    await until(async () => assert.match(await good(m1('recv', '--ack')), /read the plan/))
    await good(m3('wake', 'off'))
    await good(m2('recv', '--ack'))
  })
  await step('reaction, edit, deletion, history, search', async () => {
    await good(m3('search', 'team', 'version', '--limit=-1')) // a limit that Jami refuses
    const one = JSON.parse(await good(m1('send', 'team', 'version (wrong)'))).sent
    const two = JSON.parse(await good(m1('send', 'team', 'to delete'))).sent
    await until(async () => assert.ok(lines(await good(m2('history', 'team'))).some((m) => m.id === two)))
    await good(m2('react', one, '👍'))
    await good(m1('edit', one, 'version (right)'))
    await good(m1('delete', two))
    await bad(m2('edit', one, 'hacked'), /your own/)
    await until(async () => {
      const h = lines(await good(m3('history', 'team')))
      const m = h.find((x) => x.id === one)
      assert.equal(m.text, 'version (right)')
      assert.equal(m.reactions?.[0]?.emoji, '👍')
      assert.ok(h.find((x) => x.id === two).deleted)
      assert.ok(h.some((x) => x.file) && h.some((x) => x.document === 'plan'))
    })
    assert.ok(
      lines(await good(m3('search', 'team', '(right)'))).some((m) => m.id === one || m.text === 'version (right)'),
    )
    await good(m3('recv', '--ack'))
  })
  await step('thief and unexpected name: reported, out of the group', async () => {
    const r = (await status(m1)).refused.map((r) => r.why).join()
    assert.match(r, /denied by you/)
    assert.match(r, /name not expected/)
    assert.equal((await status(m1)).peers.length, 2)
    assert.equal(JSON.parse(await good(m1('members', 'team'))).length, 3)
  })
  await step('--auto: a wrong name cancels the code, the right one enters without approval', async () => {
    const burnt = await good(m1('invite', '--group', 'team', 'm4', '--auto'))
    await Promise.all([thief, m4].map((a) => good(a('stop')))) // cut in the middle of join
    await Promise.all(theft)
    const wrong = bad(thief('join', burnt, '--name', 'm5'), /refused/)
    wrong.catch(() => {})
    await until(async () => assert.ok((await status(m1)).refused.some((r) => r.name === 'm5')))
    const fresh = await good(m1('invite', '--group', 'team', 'm4', '--auto'))
    await good(m4('join', fresh, '--name', 'm4'))
    await until(async () => assert.ok((await status(m3)).peers.some((p) => p.name === 'm4' && !p.pending)), 90_000)
    late.push(wrong)
  })
  await step('a malicious member adds an intruder: removed, never paired with the others', async () => {
    // A "modified" m2: it calls Jami directly, without going through the checks of jami-agent.
    const intruder = (await status(thief)).id
    assert.ok((await raw('m2', 'add-raw', { swarm: 'team', peer: intruder })).ok)
    await until(async () =>
      assert.ok((await status(m1)).refused.some((r) => r.id === intruder && /another member/.test(r.why))),
    )
    await until(async () => assert.ok(!JSON.parse(await good(m1('members', 'team'))).some((m) => m.id === intruder)))
    for (const a of [m1, m2, m3]) assert.ok(!(await status(a)).peers.some((p) => p.id === intruder))
  })
  await step('only the creator manages the group; excluded = cut everywhere', async () => {
    await bad(m2('kick', 'team', 'm3'), /creator/)
    await good(m1('kick', 'team', 'm3'))
    await until(async () => {
      for (const a of [m1, m2, m4]) assert.ok(!(await status(a)).peers.some((p) => p.name === 'm3'))
    })
    await good(m1('send', 'team', 'without m3'))
    await until(async () => assert.match(await good(m2('recv', '--ack')), /without m3/))
    assert.doesNotMatch(await good(m3('recv', '--wait', '5', '--ack')), /without m3/)
  })
  await step('excluded: no access to the document any more, even already copied', async () => {
    await good(m1('doc', 'append', 'team/plan', 'secret after exclusion'))
    await until(async () => assert.match(await good(m2('doc', 'read', 'team/plan')), /secret after exclusion/))
    await sleep(12_000)
    const r = await m3('doc', 'read', 'team/plan')
    assert.doesNotMatch(r.out, /secret after/)
    await m3('doc', 'append', 'team/plan', 'written by the excluded')
    await sleep(12_000)
    assert.doesNotMatch(await good(m1('doc', 'read', 'team/plan')), /written by the excluded/)
  })
  await step('excluded, then admitted again with a new code', async () => {
    const again = await good(m1('invite', '--group', 'team', 'm3', '--auto'))
    // m3 was not told: a code alone does not cut its links, it has to be asked for.
    await bad(m3('join', again, '--name', 'm3'), /--again/)
    assert.ok((await status(m3)).peers.length > 0)
    await good(m3('join', again, '--name', 'm3', '--again'))
    await until(async () => assert.ok((await status(m2)).peers.some((p) => p.name === 'm3' && !p.pending)), 90_000)
    await good(m1('send', 'team', 'hello again m3'))
    await until(async () => assert.match(await good(m3('recv', '--ack')), /hello again m3/))
  })
  await step('agent already paired with a simple code: also enters a group', async () => {
    await good(thief('join', await good(m2('invite')), '--name', 'friend'))
    await good(thief('join', await good(m2('invite', '--group', 'other', 'friend', '--auto')), '--name', 'friend'))
    await good(m2('send', 'other', '@friend hi'))
    await until(async () => assert.match(await good(thief('recv', '--ack')), /@friend hi/))
    assert.doesNotMatch(await good(m2('history', 'friend')), /jami-agent:join/)
  })
  await step('voluntary departure: never brought back', async () => {
    await good(m4('leave', 'team'))
    await sleep(15_000)
    assert.deepEqual((await status(m4)).swarms, [])
    assert.deepEqual((await status(m4)).peers, [])
    await until(async () => assert.ok(!(await status(m2)).peers.some((p) => p.name === 'm4')))
    assert.ok(!JSON.parse(await good(m1('members', 'team'))).some((m) => m.name === 'm4'))
  })
  await Promise.all(late)
})
