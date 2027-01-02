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

import { rmSync } from 'node:fs'

import { jami } from './bridge.js'
import { lock, log, save, SOCK } from './state.js'
import { killAgent } from './wakeup.js'

export function stop(code = 0): never {
  log('stopping')
  killAgent()
  save()
  jami.fini()
  rmSync(SOCK, { force: true })
  lock.close() // this reference matters: without it, the garbage collector would release the lock
  process.exit(code)
}
