# Integrated group revisions

These are the exact **source revisions already integrated**, not necessarily
the latest commits currently on GitHub. Update this table after integrating a
group's next revision. Integration fixes are separate commits on top of these
merges; do not replace them by blindly taking an upstream file.

Repository: `MaliciousFiles/os`.

## Integration base

Pre-integration `main`: `807f9d105cfdc240787a49caca032b9213ba4bce`
(`update .gitignore`). This is the fixed starting revision for the integration,
even if `main` advances later.

## Group revisions

Per-PR changes, shared infrastructure decisions, tests, and remaining gaps:
[INTEGRATION.md](INTEGRATION.md).

| Group / subsystem | PR | Integrated source commit (full SHA) | Local merge commit |
|---|---|---|---|
| Input (PS/2 keyboard and mouse) | [#1](https://github.com/MaliciousFiles/os/pull/1) | `9b3d9b50884c317a6595eb3b94f9d769b26d8888` | `3e7dbee60a36c4be709a5a3a7ee20a343bbecaab` (via PR2) |
| Graphics | [#2](https://github.com/MaliciousFiles/os/pull/2) | `eb8ba6f0b781864918403aad394bbda7f02cdca7` | `3e7dbee60a36c4be709a5a3a7ee20a343bbecaab` |
| ELF and dynamic loading | [#3](https://github.com/MaliciousFiles/os/pull/3) | `40fc8dd62dd63cefa672568a8533f76ca2c49191` | `7bcee30ffd3cd78852e82b40bade5712c7214223` |
| Virtual memory | [#4](https://github.com/MaliciousFiles/os/pull/4) | `33c3c7f004f03f70ecffce7af0a283c81d8b02bb` | `3e7dbee60a36c4be709a5a3a7ee20a343bbecaab` (via PR2) |
| Audio (AC97) | [#5](https://github.com/MaliciousFiles/os/pull/5) | `790c8295bbcefefb419c6e77e271a2753d9ac1d4` | `ed420b5d3f8c81bdc154a089345e5e763dc2fe10` |
| Syscall and signal compatibility | [#6](https://github.com/MaliciousFiles/os/pull/6) | `94b759754db33c2aa78be70fdc188f71092d2aee` | `a5e5448c78066e3ee4d95ac67abbfe992b9fbe3d` |
| Networking | [#7](https://github.com/MaliciousFiles/os/pull/7) | `9d7c484152da07d5c1b0266db80e50d8d2ba8d11` | `91a6051a2268ef561b81cc035f2325d0335fe93f` |
| Filesystem, `/proc`, and general `/dev` support | Not supplied | Not integrated | — |
| JVM bring-up / JRE and game image | Not supplied | Not integrated | — |
| Integration and test | Local `integration` branch | See `git log integration` | Follow-up commits, not a separate group PR |

## Checking later updates (local only)

For example, fetch PR7 and compare it with the recorded revision:

```sh
git fetch origin refs/pull/7/head:refs/remotes/origin/pr/7
git log --oneline 9d7c484152da07d5c1b0266db80e50d8d2ba8d11..origin/pr/7
git diff 9d7c484152da07d5c1b0266db80e50d8d2ba8d11 origin/pr/7
```

If the branch was rebased, inspect the histories rather than assuming every
commit in the range is new work. Fetching and comparing do not change the
remote. The initial integration was published to `main` at `8b3ecfd` after
approval; the remote PR branches were not modified.
