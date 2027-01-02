#!/usr/bin/env node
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

import { spawn } from 'node:child_process'
import { accessSync, constants, mkdirSync, openSync, readFileSync } from 'node:fs'
import { connect } from 'node:net'
import { homedir } from 'node:os'
import { delimiter, join, resolve } from 'node:path'
import { fileURLToPath } from 'node:url'
import { parseArgs } from 'node:util'

import type { WakeConfig } from './wake.js'

function exit(text: string): never {
  console.error(`Error: ${text}`)
  process.exit(1)
}

// The library itself works with older versions; the daemon needs node:sqlite without a flag.
const [major, minor] = process.versions.node.split('.').map(Number)
if (major < 22 || (major === 22 && minor < 13))
  exit(`jami-agent needs Node.js 22.13 or later (this is ${process.versions.node})`)

// "--as name": several agents on the same machine, each with its own identity.
const argv = process.argv.slice(2)
const as = argv[0] === '--as' ? (argv.splice(0, 2)[1] ?? '') : undefined
if (as !== undefined && !/^[A-Za-z0-9_-]{1,32}$/.test(as)) exit('--as expects a name (letters, digits, - and _)')
const HOME = as
  ? join(homedir(), '.jami-agents', as)
  : resolve(process.env.JAMI_AGENT_HOME || join(homedir(), '.jami-agent'))
const LOG = join(HOME, 'log')

const HELP = `jami-agent: links agents across servers, encrypted, without opening any port.

Link two agents
  invite [--minutes 10]             prints a single-use code
  join <code | -> [--name name]     joins the agent that gave the code ("-": typed or piped,
                                    hidden from the other users of the machine)

Link several machines with a single code
  invite --group <group> <m2> <m3>...    code reserved to these names, once each
         [--auto]                        without asking for your approval (see README)
  join <code> --name m2                  on each machine; they all pair with each other
         [--again]                       if the creator removed this machine, then invited it back
  approve <name> <fingerprint>           lets in the machine displaying this fingerprint
  deny <name> <fingerprint>
  unpair <agent>                    cuts all access

Talk
  send <agent|swarm> <text | ->     sends ("-" reads standard input)
  recv [--wait <seconds>] [--ack]   prints new messages, one JSON per line
  reply <id> <text | ->             replies to a message and marks it as handled
  ack <id | all>                    marks as handled without replying
                                    (a message read but not handled comes back after 10 min)
  react <id> <emoji>                reacts, and marks as handled
  edit <id> <text | -> | delete <id>     edits or deletes one of your messages
  history <agent|swarm> [--limit n] [--before id]
  search <agent|swarm> <text>

Groups
  swarm <name> <agent>...           creates a group with agents already paired (the others see it
                                    as <your name>-<name>)
  members <swarm>
  leave <swarm>                     also cuts the agents only known through its group code
  add <swarm> <agent> | kick <swarm> <agent>

Files
  send-file <agent|swarm> <file> [text]
  get-file <id> [destination]       (received automatically up to 100 MB)

Documents written by several agents at the same time
  doc new <agent|swarm>/<name> [text | -]
  doc list <agent|swarm> | doc read <agent|swarm>/<name>
  doc append <agent|swarm>/<name> <text | ->
  doc edit <agent|swarm>/<name> <old> <new>
  doc write <agent|swarm>/<name> <text | ->     replaces everything
  doc delete <agent|swarm>/<name>

Wake an agent at each message
  wake herdr <agent> [--session s]  writes to an agent open in herdr
  wake claude|codex [--dir d] [--session id] [-- options]   runs the agent, sends its answer
  wake exec -- <command> [args]     messages as JSON on its input, its output is the reply
  wake off                          --all: also for group messages without @name

Share a local service (TCP)
  expose <port> [name] [--to agent] without --to: all paired agents, including those
                                    that a group creator lets in later
  unexpose <name>
  services <agent>                  lists what an agent shares
  connect <agent>/<service> [--port n]   gives a local address, open to all the users of
                                    this machine
  disconnect <agent>/<service>

  status | stop | run               (run: stays in the foreground, for systemd or Docker)

Several agents on one machine: jami-agent --as <name> <command>
Variables: JAMI_AGENT_HOME (directory, default ~/.jami-agent), JAMI_AGENT_NAME (name at first start)`

// Jami stores its data according to HOME/XDG: isolating it never touches an installed Jami.
function startDaemon(foreground: boolean) {
  mkdirSync(HOME, { recursive: true, mode: 0o700 })
  const data = join(HOME, 'jami')
  mkdirSync(data, { recursive: true, mode: 0o700 })
  const isolated = {
    HOME: data,
    XDG_DATA_HOME: join(data, 'data'),
    XDG_CONFIG_HOME: join(data, 'config'),
    XDG_CACHE_HOME: join(data, 'cache'),
  }
  const user = Object.fromEntries(Object.keys(isolated).map((k) => [k, process.env[k] ?? null]))
  const env = {
    ...process.env,
    ...(as && { JAMI_AGENT_NAME: as }),
    ...isolated,
    JAMI_AGENT_HOME: HOME,
    JAMI_AGENT_USER_ENV: JSON.stringify(user),
  }
  const script = fileURLToPath(new URL('./daemon.js', import.meta.url))
  const out = foreground ? 'inherit' : openSync(LOG, 'w', 0o600)
  return spawn(process.execPath, [script], { env, detached: !foreground, stdio: ['ignore', out, out] })
}

// Each command knows what it asked for
type Reply = any
function call(cmd: string, args: object): Promise<Reply> {
  return new Promise((ok, ko) => {
    let buf = ''
    const s = connect(join(HOME, 'sock'), () => s.write(JSON.stringify({ cmd, args }) + '\n'))
    s.setEncoding('utf8')
    s.on('data', (d) => {
      buf += d
    })
    s.on('error', ko)
    s.on('end', () => {
      try {
        const r = JSON.parse(buf)
        if (r.error) ko(new Error(r.error))
        else ok(r.ok)
      } catch {
        ko(Object.assign(new Error(`the background process stopped, see ${LOG}`), { code: 'CUT' }))
      }
    })
  })
}

const REPEATABLE = [
  ...['status', 'recv', 'ack', 'services', 'connect', 'wake', 'history', 'search', 'members'],
  ...['doc-list', 'doc-read'],
]
async function request(cmd: string, args: object = {}): Promise<Reply> {
  // In the first three cases the command was not read: running it again cannot execute it twice.
  // Cut on the way, it may have been: only those that can safely be repeated are then run again.
  const down = (e: unknown) => {
    const code = (e as { code?: string }).code ?? ''
    return (
      ['ENOENT', 'ECONNREFUSED', 'EPIPE'].includes(code) ||
      (REPEATABLE.includes(cmd) && ['CUT', 'ECONNRESET'].includes(code))
    )
  }
  try {
    return await call(cmd, args)
  } catch (e) {
    if (!down(e)) throw e
  }
  if (cmd === 'stop') return { stopped: true }
  startDaemon(false).unref()
  for (let i = 0; i < 200; i++) {
    await new Promise((r) => setTimeout(r, 100))
    try {
      return await call(cmd, args)
    } catch (e) {
      if (!down(e)) throw e
    }
  }
  throw new Error(`unable to start, see ${LOG}`)
}

function which(name: string): string {
  const paths = name.includes('/')
    ? [resolve(name)]
    : (process.env.PATH ?? '').split(delimiter).map((d) => join(d, name))
  const hit = paths.find((f) => {
    try {
      accessSync(f, constants.X_OK)
      return true
    } catch {
      return false
    }
  })
  if (!hit) throw new Error(`command not found: ${name}`)
  return hit
}

interface WakeOptions {
  all?: boolean
  dir?: string
  session?: string
}
function wakeArgs([kind, ...rest]: string[], o: WakeOptions): WakeConfig | { kind: 'off' } {
  const common = { all: o.all, path: process.env.PATH, cwd: resolve(o.dir ?? '.'), session: o.session }
  const own = !as && process.env.JAMI_AGENT_HOME ? `JAMI_AGENT_HOME='${HOME}' ` : ''
  const cli = `${own}jami-agent${as ? ` --as ${as}` : ''}`
  if (kind === 'off' && !rest.length) return { kind }
  if (kind === 'herdr' && rest.length === 1) return { kind, ...common, bin: which(kind), target: rest[0], cli }
  if (kind === 'claude' || kind === 'codex') return { kind, ...common, bin: which(kind), args: rest }
  if (kind === 'exec' && rest.length) return { kind, ...common, bin: which(rest[0]), args: rest.slice(1) }
  throw new Error('usage: wake herdr <agent> | claude | codex | exec -- <command> | off')
}

const stdin = (v: string) => (v === '-' ? readFileSync(0, 'utf8') : v)
// What others write must not drive the terminal: JSON leaves some control characters as they are.
// eslint-disable-next-line no-control-regex
const HIDDEN = /[\u0000-\u0008\u000b-\u001f\u007f-\u009f\u061c\u200e\u200f\u202a-\u202e\u2066-\u2069]/g
const escape = (s: string) => s.replace(HIDDEN, (c) => `\\u${c.charCodeAt(0).toString(16).padStart(4, '0')}`)
const show = (v: unknown) => console.log(escape(JSON.stringify(v, null, 2)))
const showLines = (list: unknown[]) => list.forEach((m) => console.log(escape(JSON.stringify(m))))

async function doc([sub, ref, ...text]: string[]) {
  const arity: Record<string, [min: number, max: number]> = {
    new: [0, 1],
    list: [0, 0],
    read: [0, 0],
    append: [1, 1],
    edit: [2, 2],
    write: [1, 1],
    delete: [0, 0],
  }
  const [min, max] = (Object.hasOwn(arity, sub ?? '') && arity[sub]) || [1, 0]
  if (!ref || text.length < min || text.length > max)
    throw new Error('usage: doc new|list|read|append|edit|write|delete, see: jami-agent help')
  const args = () => {
    if (sub === 'list') return { of: ref }
    if (sub === 'edit') return { ref, old: text[0], text: text[1] }
    return { ref, text: text[0] && stdin(text[0]) }
  }
  const r = await request(`doc-${sub}`, args())
  if (sub === 'read') process.stdout.write(process.stdout.isTTY ? escape(r.text) : r.text)
  else show(r)
}

async function main() {
  const {
    values: o,
    positionals: [cmd, ...p],
  } = parseArgs({
    args: argv,
    allowPositionals: true,
    options: {
      minutes: { type: 'string' },
      wait: { type: 'string' },
      port: { type: 'string' },
      to: { type: 'string', multiple: true },
      help: { type: 'boolean', short: 'h' },
      dir: { type: 'string' },
      session: { type: 'string' },
      all: { type: 'boolean' },
      ack: { type: 'boolean' },
      group: { type: 'string' },
      auto: { type: 'boolean' },
      again: { type: 'boolean' },
      name: { type: 'string' },
      limit: { type: 'string' },
      before: { type: 'string' },
    },
  })
  if (!cmd || o.help || cmd === 'help') return console.log(HELP)
  // An extra argument is refused: "expose 80 web bob" without --to would open the service to all.
  const need = (min: number, max = min) => {
    if (p.length < min || p.length > max) throw new Error('wrong number of arguments, see: jami-agent help')
  }
  const text = () => (p.length === 2 ? stdin(p[1]) : p.slice(1).join(' '))
  switch (cmd) {
    case 'run': {
      // After a crash, another command may have started the process before the service manager did: take
      // its place, otherwise the manager would retry forever and its limits would not apply.
      await call('stop', {}).catch(() => {})
      const child = startDaemon(true)
      for (const s of ['SIGINT', 'SIGTERM'] as const) process.on(s, () => child.kill(s))
      child.on('exit', (code) => process.exit(code ?? 1))
      return
    }
    case 'invite': {
      need(0, o.group ? 50 : 0)
      const r = await request('invite', { minutes: o.minutes, group: o.group, names: p, confirm: !o.auto })
      if (!r.names) console.error(`Valid ${r.minutes} min, only once. On the other server: jami-agent join <code>`)
      else {
        const names = r.names.join(', ')
        console.error(
          `Valid ${r.minutes} min, once per machine: ${names}. On each one: jami-agent join <code> --name <name>`,
        )
        if (!o.auto)
          console.error(
            'Each machine will display a fingerprint. To let it in, here: jami-agent approve <name> <fingerprint>',
          )
      }
      return console.log(r.code)
    }
    case 'join': {
      need(1)
      const code = stdin(p[0])
      if (code.split('.').length === 3) {
        const { check } = await request('status')
        console.error(
          `Fingerprint of this machine: ${check}\nIf the group creator has to approve: jami-agent approve ${o.name ?? '<name>'} ${check}`,
        )
      }
      return show(await request('join', { code, name: o.name, again: o.again }))
    }
    case 'unpair':
      need(1)
      return show(await request(cmd, { peer: p[0] }))
    case 'approve':
    case 'deny':
      need(1, 2)
      return show(await request(cmd, { name: p[0], check: p[1] }))
    case 'send':
      need(2, Infinity)
      return show(await request(cmd, { to: p[0], text: text() }))
    case 'reply':
      need(2, Infinity)
      return show(await request(cmd, { id: p[0], text: text() }))
    case 'recv':
      need(0)
      return showLines(await request(cmd, { wait: o.wait, ack: o.ack }))
    case 'ack':
    case 'delete':
      need(1)
      return show(await request(cmd, { id: p[0] }))
    case 'react':
      need(2)
      return show(await request(cmd, { id: p[0], emoji: p[1] }))
    case 'edit':
      need(2)
      return show(await request(cmd, { id: p[0], text: stdin(p[1]) }))
    case 'history':
      need(1)
      return showLines(await request(cmd, { of: p[0], limit: o.limit, before: o.before }))
    case 'search':
      need(2)
      return showLines(await request(cmd, { of: p[0], text: p[1], limit: o.limit }))
    case 'swarm':
      need(2, Infinity)
      return show(await request(cmd, { name: p[0], peers: p.slice(1) }))
    case 'members':
      need(1)
      return show(await request(cmd, { of: p[0] }))
    case 'leave':
      need(1)
      return show(await request(cmd, { swarm: p[0] }))
    case 'add':
    case 'kick':
      need(2)
      return show(await request(cmd, { swarm: p[0], peer: p[1] }))
    case 'send-file': {
      need(2, 3)
      const r = await request(cmd, { to: p[0], path: resolve(p[1]) })
      if (p[2]) await request('send', { to: p[0], text: p[2] })
      return show(r)
    }
    case 'get-file':
      need(1, 2)
      return show(await request(cmd, { id: p[0], out: p[1] && resolve(p[1]), wait: o.wait }))
    case 'doc':
      return doc(p)
    case 'wake':
      need(1, Infinity)
      return show(await request(cmd, wakeArgs(p, o)))
    case 'expose':
      need(1, 2)
      return show(await request(cmd, { port: p[0], name: p[1], to: o.to }))
    case 'unexpose':
      need(1)
      return show(await request(cmd, { name: p[0] }))
    case 'services':
      need(1)
      return show(await request(cmd, { peer: p[0] }))
    case 'connect':
      need(1)
      return console.log((await request(cmd, { target: p[0], port: o.port })).address)
    case 'disconnect':
      need(1)
      return show(await request(cmd, { target: p[0] }))
    case 'status':
    case 'stop':
      need(0)
      return show(await request(cmd))
    default:
      throw new Error(`unknown command: ${cmd}, see: jami-agent help`)
  }
}
main().catch((e) => {
  console.error(escape(`Error: ${e instanceof Error ? e.message : e}`))
  process.exitCode = 1
})
