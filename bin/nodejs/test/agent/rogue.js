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
// Loaded in the daemon by e2e-group.js, with NODE_OPTIONS=--import: a modified agent, which calls
// Jami directly to add somebody to a group, without the checks of jami-agent.
if (process.argv[1]?.endsWith('daemon.js')) {
  const { acc, jami } = await import('../../dist/agent/bridge.js')
  const { commands } = await import('../../dist/agent/commands.js')
  const { mySwarm } = await import('../../dist/agent/peers.js')
  commands['add-raw'] = ({ swarm, peer }) => {
    jami.addConversationMember(acc(), mySwarm(swarm), peer)
    return {}
  }
}
