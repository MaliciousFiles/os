# Tests and demos

| Directory | Contents |
|---|---|
| `regression/` | 19 finite regression tests; the default suite |
| `demos/` | Bad Apple and graphics/window demos; interactive or nonterminating |
| `input/` | Interactive keyboard/mouse test |
| `audio/` | Playback-state kernel tests and audio hardware tests |

Run commands from the repository root after sourcing the course environment:

```sh
source ../.env
make -s test                         # default regression suite
make -s integration_waits.test       # one regression
make -s -C user                      # rebuild default suite's user binaries
make -s -C user ../tests/regression/integration_waits.dir/sbin/init
```

The top-level Makefile uses checked-in user binaries; rebuild changed test
sources with `user/Makefile` first. Each `<name>.dir` contains the guest filesystem
and `/sbin/init`, with adjacent `.ok` expected output and optional `.in` input.
Sources, fixtures, and expected outputs were relocated without changing them.

Select other suites explicitly:

```sh
make -s graphics_demo.test TESTS_DIR=tests/demos QEMU_DISPLAY=vnc=127.0.0.1:1 QEMU_TIMEOUT=300
make -s -C user TESTS_DIR=../tests/demos
bash display_qemu input              # defaults to tests/input
make -s -f tests/audio/Makefile -j4 run
make -s -C tests/audio/hardware run
```

Demos may time out intentionally. The input test prints the events it receives;
its empty `.ok` does not encode an automated pass expectation.

Generated results and disk images go under `build/tests/<suite>/`; the kernel
and boot image also live under `build/`. To keep large artifacts outside the
checkout, make `build` a symlink to a directory under `/tmp/opencode` before
building (do not replace an existing build directory without inspecting it).

Relocation validation: `make -s test` passed 19/19. One parallel (`-j4`) run
failed `net_poll`'s ordered-datagram check; that test passed on an individual
rerun and in the serial suite. Networking code and the test were not changed
to address this intermittent failure.
