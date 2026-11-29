# Python PERF

Policy-aligned perf suite for `bindings/python`.

This tree is the official Python binding performance surface. It must stay
aligned with:

- `bindings/README.md` perf policy
- `doc/perf/PERF_POLICY.md`
- `doc/perf/PERF_SINGLE_TEST_POLICY.md`
- `doc/perf/PERF_MULTI_TEST_POLICY.md`

The goal is to measure Python binding boundary cost on the canonical public
surface, not to hide extra work behind helper wrappers.

## Entrypoints

- `./perf/run_benchmarks.sh`
- `./perf/run_benchmarks_multi.sh`
- `./perf/single/run_benchmarks.sh`
- `./perf/multi/run_benchmarks.sh`

Top-level wrappers must stay thin and forward directly to the suite-specific
runner so the documented execution path matches the real measurement path.

## Layout

- `perf/single/`
- `perf/multi/`
- `perf/run_benchmarks.sh`
- `perf/run_benchmarks_multi.sh`

Each pattern keeps its own executable source file. This preserves visible
ownership of the hot path and avoids a shallow mega-runner that obscures
pattern-specific costs.

## Single Suite

Single-suite measurements use the recv path only and expose the official
shared CLI:

- `--pattern`
- `--duration`
- `--msg-sizes`
- `--transports`
- `--runs`
- `--results-dir`
- `--results-tag`

Patterns:

- `PAIR`
- `PUBSUB`
- `DEALER_DEALER`
- `DEALER_ROUTER`
- `ROUTER_ROUTER`

Policy transport matrix:

- `PAIR`: `tcp`, `tls`, `ws`, `wss`, `inproc`, `ipc`
- `PUBSUB`: `tcp`, `tls`, `ws`, `wss`, `inproc`, `ipc`
- `DEALER_DEALER`: `tcp`, `tls`, `ws`, `wss`, `inproc`, `ipc`
- `DEALER_ROUTER`: `tcp`, `tls`, `ws`, `wss`, `inproc`, `ipc`
- `ROUTER_ROUTER`: `tcp`, `tls`, `ws`, `wss`, `inproc`, `ipc`

When a selected combination is outside the policy transport matrix, or the
runtime reports `protocol not supported`, the runner emits
`UNSUPPORTED,current,...` for that case. Other execution failures remain `fail`
so regressions are not hidden as unsupported cases.

## Multi Suite

The multi suite is process-isolated. The policy transport matrix for the multi
suite is `tcp`, `tls`, `ws`, `wss`. Combinations outside that matrix, or
runtimes that report `protocol not supported`, are reported as
`UNSUPPORTED,current,...`; other failures remain `fail`.

The multi runner exposes the same common CLI surface plus `--clients`.
Python multi defaults server and client context I/O threads to `1` to avoid
native callback threads contending on the GIL. Use `--io-threads 4` or
`PERF_IO_THREADS=4` for an explicit C-baseline resource comparison.

Patterns:

- `DEALER_DEALER`
- `DEALER_ROUTER_SENDSEND` (`DEALER_ROUTER` input alias)
- `ROUTER_ROUTER_SENDSEND` (`ROUTER_ROUTER` input alias)
- `DEALER_ROUTER_REQREP`
- `ROUTER_ROUTER_REQREP`
- `PUBSUB`
- `STREAM`

Shared component contract:

- `STREAM` client uses the shared core `perf_stream_client` path required
  by the perf policy and execution guide. Python sets
  `--completion-wait-ms` to `PERF_MULTI_STREAM_COMPLETION_WAIT_MS`, then
  `PERF_STREAM_COMPLETION_WAIT_MS`, then `10000` so the shared client can wait
  for the slower public Python stream server's in-flight replies after the
  active window.

## Cost Model Rules

Python perf must measure the canonical binding path, so hot paths should avoid:

- hidden payload copies
- hidden list rebuilding beyond multipart shape requirements
- unnecessary UTF-8 encoding or decoding
- helper-specific fallback behavior that the real API does not use
- benchmark-only wrappers that materially change ownership or receive shape

Fastpath helpers may exist for verification, but they must stay clearly
separated from the default canonical perf path.

## Output

Each runnable pattern prints official-style:

```text
RESULT,current,...
```

lines so the output can be consumed by the same reporting flow as other binding
perf suites.

Runner output and saved reports include:

- `## Effective Options (start)`
- `RESULT,current,...` lines
- a markdown summary table
- result files under `results/{single|multi}/report/`
- filenames shaped as `perf_<lang>_<suite>_<platform>_YYYYMMDD_HHMMSS[_<tag>].txt`

## Native extension

Perf runs the source-tree package with an in-place native extension. Build it
once per checkout, and again after changing `src/zlink/_native`. The commands
below are for Linux x86_64:

```bash
export ZLINK_CORE_SOURCE=release
export ZLINK_CORE_PACKAGE_PREFIX=/absolute/path/to/core/1.26.0/linux-x64
mkdir -p src/zlink/native/linux-x86_64
cp -a "$ZLINK_CORE_PACKAGE_PREFIX"/lib/libzlink.so* src/zlink/native/linux-x86_64/
ZLINK_CORE_PREFIX="$ZLINK_CORE_PACKAGE_PREFIX" python3 setup.py build_ext --inplace --force
```

`setup.py` requires the Core runtime payload (`libzlink.so`, `libzlink.so.0`,
`libzlink.so.<version>`) in `src/zlink/native/<platform>/`, the same layout the
release workflow stages. Run these commands from `bindings/python`.

## Smoke

Perf requires the approved Core or wheel runtime to be supplied explicitly.
The runner prints its resolved path and SHA-256 and does not fall back to the
repository build directory.

```bash
ZLINK_LIBRARY_PATH=/absolute/path/to/libzlink.so \
  ./perf/run_benchmarks.sh --smoke --pattern PAIR --msg-sizes 64 \
  --transports inproc --duration 1 --runs 1

ZLINK_LIBRARY_PATH=/absolute/path/to/libzlink.so \
  ./perf/run_benchmarks_multi.sh --smoke --pattern DEALER_ROUTER \
  --msg-sizes 64 --transports tcp --clients 1 --duration 1 --runs 1
```

Smoke mode checks lifecycle, required `RESULT` rows and exit status. It does
not write an official report.
