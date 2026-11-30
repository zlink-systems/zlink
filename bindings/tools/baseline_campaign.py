#!/usr/bin/env python3
"""Measure the Single baselines that set each language's throughput targets.

Usage: baseline_campaign.py --out DIR [--worktree REPO] [--preflight|--dry-run]
Per cell: C once, then the language once; no reruns or medians (doc/perf/PERF_POLICY.md §1,
template §2.1 "새 크기 처리량 목표"). Timeouts are recorded as hangs. A rerun resumes from the
existing JSON files; a cell that only has an .attempted marker is recorded as a hang, not rerun.
"""
import argparse
import json
import os
import re
import shutil
import signal
import subprocess
import time
from pathlib import Path

DEFAULT_SIZES = [64, 256, 1024, 4096, 16384, 65536]
DEFAULT_PATTERNS = ['PAIR', 'PUBSUB', 'DEALER_DEALER', 'DEALER_ROUTER', 'ROUTER_ROUTER',
                    'DEALER_ROUTER_REQREP', 'ROUTER_ROUTER_REQREP']
DEFAULT_TRANSPORTS = ['tcp', 'ws', 'wss', 'tls', 'inproc', 'ipc']
DEFAULT_LANGS = ['cpp', 'java', 'node', 'dotnet', 'python', 'go', 'rust']
PERF_PATH = re.compile(r'(^|/)bindings/[^/]+/perf/')
TOOLCHAIN = [('python3', ['--version']), ('java', ['-version']), ('node', ['--version']),
             ('dotnet', ['--version']), ('go', ['version']), ('cargo', ['--version']),
             ('rustc', ['--version']), ('gcc', ['--version']), ('cmake', ['--version'])]


def csv_values(value, convert=str):
    return [convert(x.strip()) for x in value.split(',') if x.strip()]


def result_dir(args, lang, pattern, transport, size):
    return args.out / lang / pattern / transport / str(size)


def core_path(args):
    base = Path.home() / '.cache/zlink/core/release' / args.core_version / 'linux-x64'
    if args.core_dir:
        return args.core_dir.resolve()
    candidates = sorted(p for p in base.iterdir() if p.is_dir()) if base.is_dir() else []
    if len(candidates) != 1:
        raise SystemExit(f'--core-dir required: expected one directory under {base}, found {len(candidates)}')
    return candidates[0]


def runtime_path(args):
    return core_path(args) / 'lib' / f'libzlink.so.{args.core_version}'


def env_for(args, lang, runtime):
    e = os.environ.copy()
    core = runtime.parent.parent
    e.update({
        'ZLINK_CORE_SOURCE': 'release', 'ZLINK_CORE_VERSION': args.core_version,
        'ZLINK_CORE_RELEASE_VERSION': args.core_version, 'ZLINK_CORE_ALLOW_VERSION_MISMATCH': '1',
        'ZLINK_CORE_RELEASE_MODE': '1', 'ZLINK_CORE_PACKAGE_PREFIX': str(core),
        'ZLINK_CORE_PREFIX': str(core), 'CORE_LIB_DIR': str(core / 'lib'),
        'ZLINK_LIBRARY_PATH': str(runtime),
        'LD_LIBRARY_PATH': str(core / 'lib') + (':' + e['LD_LIBRARY_PATH'] if e.get('LD_LIBRARY_PATH') else ''),
        'CARGO_TARGET_DIR': e.get('CARGO_TARGET_DIR') or str(args.out / 'rust-target'),
        'CGO_CFLAGS': '-I' + str(core / 'include'),
        'CGO_LDFLAGS': '-L' + str(core / 'lib') + ' -Wl,-rpath,' + str(core / 'lib'),
    })
    if lang == 'python':
        # Python's --core-version selector rejects ZLINK_LIBRARY_PATH by design.
        e.pop('ZLINK_LIBRARY_PATH', None)
        e['PYTHONPATH'] = str(args.worktree / 'bindings/python/src') + (':' + e['PYTHONPATH'] if e.get('PYTHONPATH') else '')
    return e


def base_cmd(args, lang, role, pattern, transport, size):
    target = lang if role == 'lang' else 'c'
    root = args.worktree
    out = args.out / 'runner-artifacts' / target
    argv = ['--pattern', pattern, '--transports', transport, '--msg-sizes', str(size),
            '--runs', '1', '--duration', str(args.duration), '--results-dir', str(out),
            '--results-tag', f'baseline-{lang}-{pattern}-{transport}-{size}']
    if target == 'c':
        build = args.c_build_dir or root / f'bindings/c/build-release-{args.core_version}'
        return [str(root/'bindings/c/perf/run_benchmarks.sh'), *argv, '--build-dir', str(build),
                '--reuse-build', '--core-version', args.core_version]
    argv += ['--core-version', args.core_version]
    if target in ('cpp', 'java', 'node', 'dotnet'):
        argv += ['--reuse-build']
    if target == 'go' and (root/'bindings/go/perf/build/single/perf_single').is_file():
        argv += ['--reuse-build']
    rust_target = Path(os.environ.get('CARGO_TARGET_DIR', str(args.out/'rust-target')))
    if target == 'rust' and (rust_target/'release/perf_pair').is_file():
        argv += ['--reuse-build']
    return [str(root/f'bindings/{target}/perf/run_benchmarks.sh'), *argv]


def descendants(pid):
    children = {}
    for ent in os.scandir('/proc'):
        if not ent.name.isdigit():
            continue
        try:
            stat = Path('/proc', ent.name, 'stat').read_text()
            ppid = int(stat.rsplit(')', 1)[1].split()[1])
            children.setdefault(ppid, []).append(int(ent.name))
        except (OSError, ValueError, IndexError):
            continue
    result, stack = set(), [pid]
    while stack:
        for child in children.get(stack.pop(), []):
            if child not in result:
                result.add(child)
                stack.append(child)
    return result


def gate_matches(excluded):
    found = []
    for ent in os.scandir('/proc'):
        if not ent.name.isdigit() or int(ent.name) in excluded:
            continue
        try:
            argv = [x.decode(errors='replace') for x in Path('/proc', ent.name, 'cmdline').read_bytes().split(b'\0') if x]
        except OSError:
            continue
        # A measurement is anything started from a binding perf folder (runner scripts such as
        # run_comparison.py, JVM/.NET hosts given perf paths) or a perf_* executable (ELF
        # benchmarks have no script suffix), plus the pyzmq reference benchmark.
        if any(PERF_PATH.search(x) or os.path.basename(x).startswith(('perf_', 'pyzmq_bench'))
               for x in argv):
            found.append(ent.name)
    return found


def load_state():
    load = float(Path('/proc/loadavg').read_text().split()[0])
    dstate = 0
    for ent in os.scandir('/proc'):
        if ent.name.isdigit():
            try:
                if Path('/proc', ent.name, 'stat').read_text().rsplit(')', 1)[1].split()[0] == 'D':
                    dstate += 1
            except (OSError, IndexError):
                pass
    return load, dstate, max(0.0, load - dstate)


def gated_run(cmd, cwd, env, timeout, output):
    excluded = descendants(os.getpid()) | {os.getpid()}
    while True:
        load, dstate, effective = load_state()
        matches = gate_matches(excluded)
        if effective < 3 and not matches:
            output.write(f'GATE attempt=1 start_load1={load:.2f} dstate={dstate} eff_load={effective:.2f} matching_processes=0\n')
            output.flush()
            break
        output.write(f'WAIT attempt=1 load1={load:.2f} dstate={dstate} eff_load={effective:.2f} matching_processes={len(matches)}\n')
        output.flush()
        time.sleep(30)
    proc = subprocess.Popen(cmd, cwd=cwd, env=env, stdout=output, stderr=subprocess.STDOUT,
                            start_new_session=True)
    try:
        rc = proc.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        # The runner starts perf binaries as children; stop the whole group so none of them
        # keeps running into the next cell (the old `timeout` wrapper signalled the group too).
        os.killpg(proc.pid, signal.SIGTERM)
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)
            proc.wait()
        rc = 124
    load, dstate, effective = load_state()
    output.write(f'GATE attempt=1 end_load1={load:.2f} dstate={dstate} eff_load={effective:.2f} exit={rc}\n')
    output.flush()
    return rc


def parse(log):
    content = Path(log).read_text(errors='replace') if Path(log).exists() else ''
    values = {}
    for line in content.splitlines():
        if line.startswith('RESULT,'):
            cols = line.split(',')
            if len(cols) == 7:
                try:
                    values[cols[5]] = float(cols[6])
                except ValueError:
                    pass
    runtime = None
    for line in content.splitlines():
        if line.startswith('META,core_runtime,'):
            runtime = line.split(',', 2)[2].strip()
        elif 'Perf runtime libzlink:' in line:
            runtime = line.split('Perf runtime libzlink:', 1)[1].strip()
    start = re.search(r'GATE attempt=1 start_load1=([0-9.]+)', content)
    end = re.search(r'GATE attempt=1 end_load1=([0-9.]+).*exit=([0-9-]+)', content)
    unsupported = bool(re.search(r'(^|[, :])UNSUPPORTED[, :]|unsupported_transport|unsupported pattern|not supported|protocol not supported', content, re.I))
    status = 'complete' if values.get('throughput') is not None and values.get('latency') is not None else ('미지원' if unsupported else 'failed')
    return {'throughput': values.get('throughput'), 'latency': values.get('latency'),
            'start_load': float(start.group(1)) if start else None,
            'end_load': float(end.group(1)) if end else None, 'runtime': runtime, 'status': status}


def execute(args, runtime, lang, role, pattern, transport, size):
    d = result_dir(args, lang, pattern, transport, size)
    d.mkdir(parents=True, exist_ok=True)
    log, done, marker = d/f'{role}.log', d/f'{role}.json', d/f'{role}.attempted'
    if done.exists():
        return json.loads(done.read_text())
    if marker.exists():
        info = {'status': 'hang', 'reason': 'prior attempt incomplete; not rerun', 'runtime': None}
        done.write_text(json.dumps(info, indent=2) + '\n')
        return info
    marker.write_text(time.strftime('%Y-%m-%dT%H:%M:%S%z') + '\n')
    cmd = base_cmd(args, lang, role, pattern, transport, size)
    with log.open('w') as output:
        output.write('COMMAND ' + json.dumps(cmd) + '\n')
        output.flush()
        rc = gated_run(cmd, args.worktree, env_for(args, lang, runtime), args.timeout, output)
    info = parse(log)
    if rc == 124:
        info['status'] = 'hang'
    elif rc != 0 and info['status'] not in ('complete', '미지원'):
        info['status'] = 'failed'
    info.update({'returncode': rc, 'runtime_expected': str(runtime), 'role': role})
    done.write_text(json.dumps(info, indent=2) + '\n')
    return info


def fmt(x, n=1):
    return '—' if x is None else f'{x:,.{n}f}'


def load_info(args, lang, pat, tr, size, role):
    p = result_dir(args, lang, pat, tr, size) / f'{role}.json'
    return json.loads(p.read_text()) if p.exists() else {}


def ratio_for(args, lang, pat, tr, size):
    c = load_info(args, lang, pat, tr, size, 'c').get('throughput')
    a = load_info(args, lang, pat, tr, size, 'lang').get('throughput')
    return a / c * 100 if a is not None and c else None


def write_report(args):
    lines = ['# Single 기준값 캠페인 결과', '', '## 실행 설정', '',
             f'- worktree: `{args.worktree}`', f'- Core version: `{args.core_version}`',
             f'- Core runtime: `{runtime_path(args)}`',
             '- 각 칸은 C 1회 직후 언어 1회, runs 1. timeout은 hang으로 기록하며 재실행하지 않음.', '']
    for lang in args.langs:
        runtimes = set()
        for pat in args.patterns:
            for tr in args.transports:
                for size in args.sizes:
                    x = load_info(args, lang, pat, tr, size, 'lang').get('runtime')
                    if x:
                        runtimes.add(x)
        lines += [f'## {lang}', '', f'- 확인된 runtime: {", ".join(f"`{x}`" for x in sorted(runtimes)) if runtimes else "사전 확인 전"}', '']
        for pat in args.patterns:
            lines += [f'### {pat}', '', '| Transport | Size | C msg/s | 언어 msg/s | 언어/C % | C latency ms | 언어 latency ms | latency 배수 | 시작 부하 C/언어 | 끝 부하 C/언어 | 상태 |',
                      '|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|']
            for tr in args.transports:
                for size in args.sizes:
                    c = load_info(args, lang, pat, tr, size, 'c')
                    a = load_info(args, lang, pat, tr, size, 'lang')
                    rv = ratio_for(args, lang, pat, tr, size)
                    cl, al = c.get('latency'), a.get('latency')
                    lat = al/cl if al is not None and cl else None
                    state = f'{a.get("status", "미완료")}/C:{c.get("status", "미완료")}'
                    lines.append(f'| {tr} | {size} | {fmt(c.get("throughput"))} | {fmt(a.get("throughput"))} | {fmt(rv)}% | {fmt(cl,3)} | {fmt(al,3)} | {fmt(lat,2)}× | {fmt(c.get("start_load"),2)}/{fmt(a.get("start_load"),2)} | {fmt(c.get("end_load"),2)}/{fmt(a.get("end_load"),2)} | {state} |')
            lines.append('')
        lines += [f'### {lang} 구간 요약 (inproc 포함, 판정 제외)', '', '| Pattern | Transport | ≤1KiB 비율 평균 | ≥4KiB 비율 최소 | 6칸 latency 배수 평균 | 메모 |', '|---|---|---:|---:|---:|---|']
        for pat in args.patterns:
            for tr in args.transports:
                small = [ratio_for(args, lang, pat, tr, s) for s in args.sizes if s <= 1024]
                large = [ratio_for(args, lang, pat, tr, s) for s in args.sizes if s >= 4096]
                vals = []
                for s in args.sizes:
                    c = load_info(args, lang, pat, tr, s, 'c')
                    a = load_info(args, lang, pat, tr, s, 'lang')
                    if c.get('latency') and a.get('latency'):
                        vals.append(a['latency']/c['latency'])
                avgsmall = sum(small)/len(small) if small and all(x is not None for x in small) else None
                ming = min(large) if large and all(x is not None for x in large) else None
                avglat = sum(vals)/len(vals) if len(vals) == len(args.sizes) and vals else None
                lines.append(f'| {pat} | {tr} | {fmt(avgsmall)}% | {fmt(ming)}% | {fmt(avglat,2)}× | {"판정 제외" if tr == "inproc" else ""} |')
        lines += ['', f'### {lang} 분류별 요약 (inproc 제외)', '', '| 분류 | ≤1KiB 최소 / 중앙값 | ≥4KiB 최소 / 중앙값 |', '|---|---:|---:|']
        groups = [('단순', ['PAIR', 'PUBSUB', 'DEALER_DEALER']), ('routed', ['DEALER_ROUTER', 'ROUTER_ROUTER']),
                  ('req-reply', ['DEALER_ROUTER_REQREP', 'ROUTER_ROUTER_REQREP'])]
        for cat, pats in groups:
            band_vals = []
            for band in ([s for s in args.sizes if s <= 1024], [s for s in args.sizes if s >= 4096]):
                vals = []
                for pat in pats:
                    if pat not in args.patterns:
                        continue
                    for tr in args.transports:
                        if tr == 'inproc' or not band:
                            continue
                        arr = [ratio_for(args, lang, pat, tr, s) for s in band]
                        v = (sum(arr)/len(arr) if all(x is not None for x in arr) else None) if band[0] <= 1024 else (min(arr) if all(x is not None for x in arr) else None)
                        if v is not None:
                            vals.append(v)
                vals.sort()
                med = (vals[len(vals)//2] if len(vals)%2 else (vals[len(vals)//2-1]+vals[len(vals)//2])/2) if vals else None
                band_vals.append(f'{fmt(min(vals) if vals else None)}% / {fmt(med)}%')
            lines.append(f'| {cat} | {band_vals[0]} | {band_vals[1]} |')
        lines.append('')
    (args.out/'report.md').write_text('\n'.join(lines) + '\n')


def selected_cells(args, langs=None):
    for lang in langs or args.langs:
        for pat in args.patterns:
            for tr in args.transports:
                for size in args.sizes:
                    yield lang, pat, tr, size


def write_toolchain(args):
    """Record which toolchains the inherited environment resolved to, for reproduction."""
    lines = [f'PATH={os.environ.get("PATH", "")}']
    for name in ('CARGO_HOME', 'RUSTUP_HOME', 'DOTNET_ROOT', 'JAVA_HOME', 'CARGO_TARGET_DIR'):
        lines.append(f'{name}={os.environ.get(name, "")}')
    for tool, flags in TOOLCHAIN:
        path = shutil.which(tool)
        if not path:
            lines.append(f'{tool}: not found')
            continue
        try:
            out = subprocess.run([path, *flags], capture_output=True, text=True, timeout=30)
            first = (out.stdout or out.stderr).strip().splitlines()
            lines.append(f'{tool}: {os.path.realpath(path)} :: {first[0] if first else "(no output)"}')
        except (OSError, subprocess.TimeoutExpired) as exc:
            lines.append(f'{tool}: {path} :: {exc}')
    (args.out / 'toolchain.txt').write_text('\n'.join(lines) + '\n')


def run_preflight(args, runtime):
    for lang in args.langs:
        for tr in ('tcp', 'wss'):
            if tr not in args.transports:
                continue
            d = result_dir(args, lang, 'PAIR', tr, 64)
            c = execute(args, runtime, lang, 'c', 'PAIR', tr, 64)
            a = execute(args, runtime, lang, 'lang', 'PAIR', tr, 64)
            ratio = a.get('throughput')/c.get('throughput')*100 if a.get('throughput') and c.get('throughput') else None
            print(f'PREFLIGHT {lang} PAIR {tr} 64 c={c.get("status")}:{fmt(c.get("throughput"))} lang={a.get("status")}:{fmt(a.get("throughput"))} ratio={fmt(ratio)}%', flush=True)
            if c.get('status') != 'complete' or a.get('status') != 'complete' or c.get('runtime') != str(runtime) or a.get('runtime') != str(runtime):
                stamp = time.strftime('%Y%m%d-%H%M%S')
                for role, info in [('c', c), ('lang', a)]:
                    if info.get('status') != 'complete' or info.get('runtime') != str(runtime):
                        failed = args.out/'failed-preflight'/lang/tr/stamp/role
                        failed.mkdir(parents=True, exist_ok=True)
                        for suffix in ('log', 'json', 'attempted'):
                            src = d/f'{role}.{suffix}'
                            if src.exists():
                                shutil.move(str(src), str(failed/src.name))
                print(f'PREFLIGHT_FAILED {lang} {tr}; inspect {d}', flush=True)
                return 1
        write_report(args)
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--out', required=True, type=Path, help='result folder')
    ap.add_argument('--worktree', type=Path, default=Path(__file__).resolve().parents[2])
    ap.add_argument('--core-dir', type=Path)
    ap.add_argument('--core-version', default='1.26.0')
    ap.add_argument('--langs', default=','.join(DEFAULT_LANGS))
    ap.add_argument('--patterns', default=','.join(DEFAULT_PATTERNS))
    ap.add_argument('--transports', default=','.join(DEFAULT_TRANSPORTS))
    ap.add_argument('--sizes', default=','.join(map(str, DEFAULT_SIZES)))
    ap.add_argument('--duration', type=int, default=5)
    ap.add_argument('--timeout', type=int, default=120)
    ap.add_argument('--c-build-dir', type=Path)
    ap.add_argument('--preflight', action='store_true')
    ap.add_argument('--dry-run', action='store_true')
    args = ap.parse_args()
    args.out = args.out.expanduser().resolve()
    args.worktree = args.worktree.expanduser().resolve()
    args.c_build_dir = args.c_build_dir.expanduser().resolve() if args.c_build_dir else None
    args.langs = csv_values(args.langs)
    args.patterns = csv_values(args.patterns)
    args.transports = csv_values(args.transports)
    args.sizes = csv_values(args.sizes, int)
    runtime = runtime_path(args)
    if args.dry_run:
        for lang, pat, tr, size in selected_cells(args):
            for role in ('c', 'lang'):
                cmd = base_cmd(args, lang, role, pat, tr, size)
                print(f'CELL {lang} {pat} {tr} {size} role={role} cwd={args.worktree}\n  {" ".join(cmd)}')
        return
    args.out.mkdir(parents=True, exist_ok=True)
    write_toolchain(args)
    if args.preflight:
        raise SystemExit(run_preflight(args, runtime))
    for lang in args.langs:
        for _, pat, tr, size in selected_cells(args, [lang]):
            # execute() returns the stored JSON when a role already finished (resume).
            c = execute(args, runtime, lang, 'c', pat, tr, size)
            a = execute(args, runtime, lang, 'lang', pat, tr, size)
            ratio = a.get('throughput')/c.get('throughput')*100 if a.get('throughput') and c.get('throughput') else None
            print(f'CELL {lang} {pat} {tr} {size} c={c.get("status")} lang={a.get("status")} ratio={fmt(ratio)}%', flush=True)
        write_report(args)
        print(f'LANG_COMPLETE {lang}', flush=True)
    write_report(args)
    print('CAMPAIGN_COMPLETE', flush=True)


if __name__ == '__main__':
    main()
