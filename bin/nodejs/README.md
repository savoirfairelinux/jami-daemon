# @savoirfairelinux/jami-core

Jami daemon Node.js bindings with TypeScript types.

This package loads the platform-specific native addon from the matching optional dependency package:

- `@savoirfairelinux/jami-core-darwin-arm64`
- `@savoirfairelinux/jami-core-linux-arm64`
- `@savoirfairelinux/jami-core-linux-x64`

Install `@savoirfairelinux/jami-core` directly. npm will install the supported native package for the current platform when available.

## Account and contact metadata

The metadata getters and setters use a `BlobMap`: keys are strings and
values are byte buffers. For example, with the loaded addon `jami`:

```js
const updates = new jami.BlobMap()
const value = new jami.Blob()
for (const byte of [0x00, 0x80, 0xff]) value.add(byte)
updates.set('example', value)
jami.setAccountMetadata(accountId, updates)
```

`AccountMetadataChanged` and `ContactMetadataChanged` deliver the full
snapshot as an object with Node.js `Buffer` values. An empty buffer is a
stored value, not a deletion.

## jami-agent: a command line for agents

The package also installs `jami-agent`, a command that links AI agents, or any
program, running on different machines: messages, files, shared documents and
TCP services, peer to peer and encrypted. It needs Node.js 22.13 or later; the
library itself does not. It keeps its own Jami account in `~/.jami-agent`.

```bash
jami-agent invite                  # server A: prints a single-use code
jami-agent join <code>             # server B
jami-agent send <agent> "tests are green"
jami-agent recv --wait 300         # one JSON per line
```

`jami-agent help` lists the commands, and the
[user manual](https://docs.jami.net/en_US/user/jami-agent.html) explains how to
link several machines and wake up an agent at each message. The design is
described in [ADR-016](../../doc/adr/ADR-016-command-line-for-agents.md).

`npm test` checks the logic alone. `npm run test:e2e` runs disposable agents on
the real Jami network and takes several minutes. It uses the installed native
package: to test a local build, copy `build/Release/jamid.node` over the one in
`node_modules/@savoirfairelinux/jami-core-<platform>-<arch>`.
