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
// Waking agents, end to end: node test/agent/e2e-wake.js
import assert from 'node:assert/strict'
import { existsSync, readFileSync, writeFileSync } from 'node:fs'
import { join } from 'node:path'

import { e2e, good, pair, sleep, step } from './common.js'

await e2e(async ({ root, agent, crash }) => {
  const script = (name, body) => {
    const f = join(root, name)
    writeFileSync(f, `#!/bin/sh\n${body}\n`, { mode: 0o700 })
    return f
  }
  const next = async (a) => JSON.parse((await good(a('recv', '--wait', '60', '--ack'))).split('\n')[0])

  // Each scenario has its own pair, to run in parallel.
  const scenarios = [
    async () => {
      const [a, b] = [agent('a1'), agent('b1')]
      await pair(a, b)
      await good(
        b(
          'wake',
          'exec',
          '--',
          script(
            'fail-once',
            `[ -f ${root}/seen ] && { cat >/dev/null; echo answer; exit; }; touch ${root}/seen; exit 1`,
          ),
        ),
      )
      await step('failing agent: woken up again, then replies', async () => {
        await good(a('send', 'b1', 'question'))
        const m = await next(a)
        assert.equal(m.text, 'answer')
        assert.equal(JSON.parse(await good(b('status'))).inbox, 0)
      })
    },
    async () => {
      const [a, b] = [agent('a2'), agent('b2')]
      await pair(a, b)
      await good(
        b(
          'wake',
          'exec',
          '--',
          script(
            'slow',
            `echo x >> ${root}/runs; [ $(wc -l < ${root}/runs) -eq 1 ] && exec sleep 60; cat >/dev/null; echo done`,
          ),
        ),
      )
      await step('kill -9 in the middle of the work: nothing is lost', async () => {
        await good(a('send', 'b2', 'long work'))
        while (!existsSync(join(root, 'runs'))) await sleep(200)
        crash('b2')
        await good(b('status'))
        assert.equal((await next(a)).text, 'done')
      })
    },
    async () => {
      const [a, b] = [agent('a3'), agent('b3')]
      await pair(a, b)
      const loop = (name) => script(name, `cat >/dev/null; echo x >> ${root}/${name}.count; echo "again"`)
      await Promise.all([good(a('wake', 'exec', '--', loop('la'))), good(b('wake', 'exec', '--', loop('lb')))])
      await step('two agents replying to each other forever: the loop stops', async () => {
        await good(a('send', 'b3', 'go'))
        const count = () =>
          ['la', 'lb'].reduce(
            (n, f) =>
              n +
              (existsSync(join(root, `${f}.count`)) ? readFileSync(join(root, `${f}.count`), 'utf8').length / 2 : 0),
            0,
          )
        while (!count()) await sleep(200)
        let last = -1
        for (const end = Date.now() + 50_000; Date.now() < end && count() !== last;) {
          last = count()
          await sleep(5000)
        }
        assert.equal(count(), 20)
      })
    },
    async () => {
      const [a, b, c] = [agent('a4'), agent('b4'), agent('c4')]
      await Promise.all([pair(a, b), pair(a, c)])
      for (const x of [b, c])
        await good(x('wake', 'exec', '--', script('who', 'cat >/dev/null; echo "here $JAMI_AGENT_NAME"')))
      await step('group: only the named agent is woken up', async () => {
        await good(a('swarm', 'team', 'b4', 'c4'))
        await good(a('send', 'team', '@b4 are you there?'))
        const m = await next(a)
        assert.deepEqual([m.from, m.swarm, m.text], ['b4', 'team', 'here b4'])
        await sleep(3000)
        assert.equal(await good(a('recv', '--ack')), '')
        assert.match(await good(c('recv')), /are you there/)
        assert.equal(await good(c('recv')), '') // read, but kept until "ack"
        assert.ok(JSON.parse(await good(c('status'))).inbox > 0)
      })
    },
  ]
  const results = await Promise.allSettled(scenarios.map((f) => f()))
  const failed = results.filter((r) => r.status === 'rejected').map((r) => r.reason)
  if (failed.length) throw new AggregateError(failed)
})
