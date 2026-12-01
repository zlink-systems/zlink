#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD="${BUILD:-$ROOT/build-load}"
JOB="${JOB:-/home/ulalax/kjobs/udp8}"
RUN_LOAD="${RUN_LOAD:-1}"
RUN_AGE="${RUN_AGE:-0}"
ONLY_PHASE="${ONLY_PHASE:-all}"
ulimit -n 32768
mkdir -p "$JOB/logs" "$JOB/csv"
host_activity() {
    python3 - <<'PYACT'
import os, time, re
def sample():
    out={}
    for name in os.listdir('/proc'):
        if not name.isdigit(): continue
        try:
            s=open(f'/proc/{name}/stat').read(); tail=s[s.rfind(')')+2:].split()
            out[int(name)]=(s[ s.find('(')+1:s.rfind(')') ],int(tail[11])+int(tail[12]),tail[0])
        except (OSError,ValueError,IndexError): pass
    return out
a=sample(); started=time.monotonic(); time.sleep(1); b=sample(); duration=time.monotonic()-started; hz=os.sysconf('SC_CLK_TCK'); hot=cc=ct=clients=servers=builds=0
for pid,(comm,ticks,state) in b.items():
    if comm=='cc1plus': cc+=1
    if comm=='ctest': ct+=1
    if comm=='udp_load_client': clients+=1
    if comm=='zlink_udp_serve': servers+=1
    try: cmd=open(f'/proc/{pid}/cmdline','rb').read().replace(b'\0',b' ').decode(errors='ignore')
    except OSError: cmd=''
    old=a.get(pid)
    cpu_pct=0 if not old else (ticks-old[1])*100/hz/duration
    if comm=='cc1plus' or 'tsc -b' in cmd or re.search(r'(^|/)(cmake --build|ninja|make|javac|cargo build|mvn .*compile|gradle .*build)( |$)|dotnet build|npm (ci|install|pack|run (build|compile))|pnpm (install|build)|yarn (install|build)',cmd):
        if cpu_pct>=1 or state in ('R','D'): builds+=1
    if pid in (os.getpid(),os.getppid()): continue
    if cpu_pct>=20: hot+=1
print(cc,ct,hot,clients,servers,builds)
PYACT
}
while :; do
    read -r active_comp active_test active_hot active_clients active_servers active_builds <<<"$(host_activity)"
    ((active_comp==0 && active_test==0 && active_clients==0 && active_builds==0)) && break
    echo "WAIT_PREBUILD cc1plus=$active_comp ctest=$active_test build_processes=$active_builds hot_external_processes=$active_hot load_clients=$active_clients udp_servers=$active_servers $(date -Is)" >&2
    sleep 20
done
cmake -S "$ROOT" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release -DZLINK_UDP_CRYPTO=sodium
cmake --build "$BUILD" -j8

readonly PROTOCOL=0x11223344556677
readonly KEY=0000000000000000000000000000000000000000000000000000000000000000
readonly CPU_COUNT="$(nproc)"
readonly PROC_TICKS="$(getconf CLK_TCK)"
mapfile -t AVAILABLE_CPUS < <(python3 - <<'PYCPU'
import os
for cpu in sorted(os.sched_getaffinity(0)): print(cpu)
PYCPU
)
GENERATOR_PROCESSES="${GENERATOR_PROCESSES:-8}"
SERVER_PROCESSES_N="${SERVER_PROCESSES_N:-8}"

make_ports() {
    local base="$1" count="$2"; local result=(); local i
    for ((i=0; i<count; ++i)); do result+=("127.0.0.1:$((base+i))"); done
    local IFS=,
    echo "${result[*]}"
}

host_state() {
    local label="$1" path="$2"
    {
        echo "label=$label timestamp=$(date -Is)"
        uptime
        printf 'cc1plus='; ps -eo comm | awk '$1=="cc1plus"{n++} END{print n+0}'
        printf 'ctest='; ps -eo comm | awk '$1=="ctest"{n++} END{print n+0}'
        printf 'build_processes='; ps -eo args | awk '/(^|[[:space:]])(cc1plus|ninja|make|javac|tsc -b|cargo build)([[:space:]]|$)|dotnet build|cmake --build/ && !/awk/ {n++} END{print n+0}'
        printf 'load_clients='; ps -eo comm | awk '$1=="udp_load_client"{n++} END{print n+0}'
        printf 'udp_servers='; ps -eo comm | awk '$1=="zlink_udp_server"{n++} END{print n+0}'
        ps -eo pid,comm,pcpu,args --sort=-pcpu | head -20
        awk '/MemAvailable:/ {print}' /proc/meminfo
        grep '^Udp:' /proc/net/snmp
        ss -u -a -n -m 2>/dev/null | head -240
    } >"$path"
}

sample_processes() {
    local label="$1" output="$2" server_count="$3" sampler_cpu="$4"; shift 4
    taskset -c "$sampler_cpu" python3 - "$label" "$output" "$CPU_COUNT" "$PROC_TICKS" "$server_count" "$@" <<'PY'
import csv, os, sys, time, subprocess
label, path = sys.argv[1:3]
cpus, ticks, server_count = int(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5])
pids = [int(x) for x in sys.argv[6:]]
def cpu_ticks(pid):
    try:
        s = open(f"/proc/{pid}/stat").read(); tail = s[s.rfind(')')+2:].split()
        return int(tail[11]) + int(tail[12])
    except (OSError, ValueError, IndexError): return None
def rss_kib(pid):
    try:
        for line in open(f"/proc/{pid}/status"):
            if line.startswith('VmRSS:'): return int(line.split()[1])
    except OSError: pass
    return 0
def count(name):
    n=0
    for x in os.listdir('/proc'):
        if not x.isdigit(): continue
        try: n += open(f'/proc/{x}/comm').read().strip()==name
        except OSError: pass
    return n
def all_process_ticks():
    result={}
    for x in os.listdir('/proc'):
        if not x.isdigit(): continue
        try:
            stat=open(f'/proc/{x}/stat').read(); comm=open(f'/proc/{x}/comm').read().strip()
            tail=stat[stat.rfind(')')+2:].split(); result[int(x)]=(comm,int(tail[11])+int(tail[12]))
        except (OSError,ValueError,IndexError): pass
    return result
def udp_stats(pid):
    try:
        inodes=set()
        for fd in os.listdir(f'/proc/{pid}/fd'):
            target=os.readlink(f'/proc/{pid}/fd/{fd}')
            if target.startswith('socket:['): inodes.add(target[8:-1])
        drops=rxq=sockets=0
        for table in ('/proc/net/udp','/proc/net/udp6'):
            try: lines=open(table).read().splitlines()[1:]
            except OSError: continue
            for line in lines:
                cols=line.split()
                if len(cols)>12 and cols[9] in inodes:
                    sockets+=1; rxq+=int(cols[4].split(':')[1],16); drops+=int(cols[12])
        return sockets,rxq,drops
    except OSError: return 0,0,0
with open(path, 'w', newline='') as f:
    w=csv.writer(f); w.writerow(['phase','elapsed_s','pid','role','cpu_pct_one_core','cpu_pct_machine','rss_kib','memavailable_kib','load1','cc1plus','ctest','udp_load_client','udp_sockets','udp_rx_queue_bytes','udp_socket_drops','udp_server_processes','other_hot_processes','build_processes'])
    prev={p:cpu_ticks(p) for p in pids}; all_prev=all_process_ticks(); last=time.monotonic(); start=last
    while any(os.path.exists(f'/proc/{p}') for p in pids):
        time.sleep(1); now=time.monotonic(); dt=now-last
        try: mem=int(next(x.split()[1] for x in open('/proc/meminfo') if x.startswith('MemAvailable:')))
        except (OSError, StopIteration, ValueError): mem=0
        try: load=float(open('/proc/loadavg').read().split()[0])
        except (OSError, ValueError): load=0
        cc=count('cc1plus'); ct=count('ctest'); lc=count('udp_load_client'); us=count('zlink_udp_serve')
        all_now=all_process_ticks(); builds=0
        for q,(name,ticks_now) in all_now.items():
            try: cmd=open(f'/proc/{q}/cmdline','rb').read().replace(b'\0',b' ').decode(errors='ignore')
            except OSError: cmd=''
            old=all_prev.get(q)
            cpu_pct=0 if not old or now<=last else (ticks_now-old[1])/ticks/(now-last)*100
            try: state=open(f'/proc/{q}/stat').read().split(') ',1)[1][0]
            except (OSError,IndexError): state=''
            if (name=='cc1plus' or any(token in cmd for token in ('cmake --build','ninja','make ','javac','tsc -b','cargo build','dotnet build','mvn ','npm ci','npm install','npm pack','npm run build','npm run compile','pnpm build','pnpm install','yarn build','yarn install','gradle '))) and (cpu_pct>=1 or state in ('R','D')): builds+=1
        hot=0
        for q,(name,ticks_now) in all_now.items():
            if q in pids or q in (os.getpid(),os.getppid()): continue
            old=all_prev.get(q)
            if old and now>last and (ticks_now-old[1])/ticks/(now-last)*100>=20: hot+=1
        for idx,p in enumerate(pids):
            cur=cpu_ticks(p)
            if cur is None: continue
            old=prev.get(p); cpu=0 if old is None or dt<=0 else max(0,(cur-old)/ticks/dt*100)
            role=f'server{idx+1}' if idx < server_count else f'client{idx-server_count+1}'
            sockets,rxq,drops=udp_stats(p) if idx < server_count else (0,0,0)
            w.writerow([label,round(now-start,3),p,role,round(cpu,3),round(cpu/cpus,3),rss_kib(p),mem,load,cc,ct,lc,sockets,rxq,drops,us,hot,builds])
        f.flush(); prev={p:cpu_ticks(p) for p in pids}; all_prev=all_now; last=now
PY
}

wait_for_clean_host() {
    local comp tests hot active_clients active_servers counts
    while :; do
        counts="$(host_activity)"
        read -r comp tests hot active_clients active_servers builds <<<"$counts"
        if ((comp==0 && tests==0 && active_clients==0 && builds==0)); then return 0; fi
        echo "WAIT_HOST_BUILD_TEST cc1plus=$comp ctest=$tests build_processes=$builds hot_external_processes=$hot load_clients=$active_clients udp_servers=$active_servers $(date -Is)" | tee -a "$JOB/logs/wait-host.log"
        sleep 20
    done
}

run_phase_once() {
    local clients="$1" processes="$2" base="$3" label="$4" attempt="$5"
    local suffix="${label}-attempt${attempt}"
    local object_count=$(((clients+63)/64))
    local all_ports; all_ports="$(make_ports "$base" "$object_count")"
    local -a ports=(); IFS=, read -r -a ports <<< "$all_ports"
    local -a server_pids=() client_pids=() local_ports=()
    local index=0 p port_count
    local generator_cpu_count=$(( ${#AVAILABLE_CPUS[@]} - processes - 1 ))
    host_state "${suffix}-before" "$JOB/logs/state-${suffix}-before.log"
    for ((p=0; p<processes; ++p)); do
        port_count=$(((object_count-p+processes-1)/processes)); local_ports=()
        for ((; index<object_count && ${#local_ports[@]}<port_count; ++index)); do local_ports+=("${ports[index]#*:}"); done
        if ((${#local_ports[@]}==0)); then break; fi
        local joined; local saved_ifs="$IFS"; IFS=,; joined="${local_ports[*]}"; IFS="$saved_ifs"
        ZLINK_UDP_SERVER_METRICS="$JOB/csv/server-${suffix}-${p}.csv" taskset -c "${AVAILABLE_CPUS[p]}" \
            "$BUILD/zlink_udp_server" "$joined" "$PROTOCOL" "$KEY" 60 >"$JOB/logs/server-${suffix}-${p}.log" 2>&1 & server_pids+=("$!")
    done
    sleep 2
    for p in "${server_pids[@]}"; do
        local state; state="$(ps -o stat= -p "$p" 2>/dev/null || true)"
        if [[ -z "$state" || "$state" == Z* ]]; then
            echo "server failed to start pid=$p phase=$suffix" >&2
            for q in "${server_pids[@]}"; do kill -INT "$q" 2>/dev/null || true; done
            for q in "${server_pids[@]}"; do wait "$q" 2>/dev/null || true; done
            return 2
        fi
    done
    local port_arg; port_arg="$(IFS=,; echo "${ports[*]}")"
    local base_per=$((clients/GENERATOR_PROCESSES)) extra=$((clients%GENERATOR_PROCESSES)) g n
    for ((g=0;g<GENERATOR_PROCESSES;++g)); do
        n=$base_per; ((g<extra)) && ((n+=1))
        ((n==0)) && continue
        taskset -c "${AVAILABLE_CPUS[$((processes + g % generator_cpu_count))]}" "$BUILD/udp_load_client" --ports "$port_arg" --clients "$n" --client-id-base "$((100000+g*20000))" \
            --duration 80 --ramp-seconds 20 --idle-percent 70 --hz20-percent 20 --hz60-percent 10 --unreliable-bytes 64 --reliable-bytes 256 --reliable-ms 1000 \
            --csv "$JOB/csv/client-${suffix}-${g}.csv" >"$JOB/logs/client-${suffix}-${g}.log" 2>&1 & client_pids+=("$!")
    done
    sample_processes "$suffix" "$JOB/csv/process-${suffix}.csv" "${#server_pids[@]}" "${AVAILABLE_CPUS[$((${#AVAILABLE_CPUS[@]}-1))]}" "${server_pids[@]}" "${client_pids[@]}" & local sampler_pid=$!
    local stopped=0
    while :; do
        local alive=0; for p in "${client_pids[@]}"; do kill -0 "$p" 2>/dev/null && ((alive+=1)); done
        ((alive==0)) && break
        if (( $(awk '/MemAvailable:/ {print $2}' /proc/meminfo) < 6291456 )); then
            stopped=1; for p in "${client_pids[@]}"; do kill -INT "$p" 2>/dev/null || true; done; break
        fi
        sleep 1
    done
    local client_status=0
    for p in "${client_pids[@]}"; do wait "$p" || client_status=$?; done
    kill -INT "${server_pids[@]}" 2>/dev/null || true
    for p in "${server_pids[@]}"; do wait "$p" || true; done
    wait "$sampler_pid" || true
    host_state "${suffix}-after" "$JOB/logs/state-${suffix}-after.log"
    if ((stopped)); then echo "STOPPED_MEMAVAILABLE_BELOW_6G phase=$suffix" | tee -a "$JOB/logs/stop-$suffix.log"; fi
    python3 - "$JOB" "$suffix" "$label" <<'PYAGG'
import csv, glob, sys
job,suffix,label=sys.argv[1:]
paths=sorted(glob.glob(f'{job}/csv/client-{suffix}-*.csv'))
rows=[]
for path in paths:
    with open(path,newline='') as f: rows.append(list(csv.DictReader(f)))
if rows and rows[0]:
    fields=list(rows[0][0].keys())
    with open(f'{job}/load-{label}.csv','w',newline='') as f:
        w=csv.DictWriter(f,fieldnames=fields); w.writeheader()
        for idx in range(min(map(len,rows))):
            out={k:rows[0][idx][k] for k in fields}
            for k in fields:
                if k in ('elapsed_s','state_age_p95_us','state_age_p99_us'): continue
                out[k]=str(sum(int(float(r[idx][k])) for r in rows))
            w.writerow(out)
PYAGG
    local overlap high_cpu
    overlap="$(awk -F, -v n="$GENERATOR_PROCESSES" 'NR>1 && ($10>0 || $11>0 || $12>n || $18>0){bad++} END{print bad+0}' "$JOB/csv/process-${suffix}.csv")"
    high_cpu="$(awk -F, '$4 ~ /^client/ && $2>=20 && $2<=80 && $5>=80 {bad++} END{print bad+0}' "$JOB/csv/process-${suffix}.csv")"
    if ((overlap>0)); then return 9; fi
    if ((high_cpu>0)); then return 10; fi
    return "$client_status"
}

run_phase() {
    local clients="$1" processes="$2" base="$3" label="$4" attempt=1 status=0
    if (( ${#AVAILABLE_CPUS[@]} < processes + 2 )); then
        echo "need enough allowed CPUs for generators, servers, and sampler" >&2
        return 2
    fi
    while :; do
        wait_for_clean_host
        run_phase_once "$clients" "$processes" "$base" "$label" "$attempt" || status=$?
        if ((status==9)); then
            echo "INVALID_OVERLAP phase=$label attempt=$attempt; retrying" | tee -a "$JOB/logs/retries.log"
            ((attempt+=1)); status=0; continue
        fi
        if ((status==10)); then
            local generator_cpu_count=$(( ${#AVAILABLE_CPUS[@]} - processes - 1 ))
            local max_clients=$((generator_cpu_count * 2))
            ((max_clients>clients)) && max_clients=$clients
            if ((GENERATOR_PROCESSES < max_clients)); then
                local next=$((GENERATOR_PROCESSES * 2)); ((next>max_clients)) && next=$max_clients
                echo "INVALID_GENERATOR_CPU phase=$label clients=$GENERATOR_PROCESSES; retrying with $next" | tee -a "$JOB/logs/retries.log"
                GENERATOR_PROCESSES=$next; ((attempt+=1)); status=0; continue
            fi
            echo "INVALID_GENERATOR_CPU_LIMIT phase=$label clients=$GENERATOR_PROCESSES" | tee -a "$JOB/logs/retries.log"
            return 10
        fi
        return "$status"
    done
}

STATE_LOG="$JOB/logs/start-state-$(date +%Y%m%d-%H%M%S).log"
echo "START $(date -Is)" | tee "$STATE_LOG"
uptime | tee -a "$STATE_LOG"
awk '/MemAvailable:/ {print}' /proc/meminfo | tee -a "$STATE_LOG"
printf 'nofile_soft=%s nofile_hard=%s\n' "$(ulimit -Sn)" "$(ulimit -Hn)" | tee -a "$STATE_LOG"

if [[ "$RUN_LOAD" == 1 ]]; then
    if [[ "$ONLY_PHASE" == all || "$ONLY_PHASE" == 1000x1p ]]; then run_phase 1000 1 24000 1000x1p; fi
    if [[ "$ONLY_PHASE" == all || "$ONLY_PHASE" == 1000x${SERVER_PROCESSES_N}p ]]; then run_phase 1000 "$SERVER_PROCESSES_N" 26000 "1000x${SERVER_PROCESSES_N}p"; fi
    if [[ "$ONLY_PHASE" == all || "$ONLY_PHASE" == 5000x1p ]]; then run_phase 5000 1 24400 5000x1p; fi
    if [[ "$ONLY_PHASE" == all || "$ONLY_PHASE" == 5000x${SERVER_PROCESSES_N}p ]]; then run_phase 5000 "$SERVER_PROCESSES_N" 27000 "5000x${SERVER_PROCESSES_N}p"; fi
    if [[ "$ONLY_PHASE" == all || "$ONLY_PHASE" == 10000x1p ]]; then run_phase 10000 1 24800 10000x1p; fi
    if [[ "$ONLY_PHASE" == all || "$ONLY_PHASE" == 10000x${SERVER_PROCESSES_N}p ]]; then run_phase 10000 "$SERVER_PROCESSES_N" 28000 "10000x${SERVER_PROCESSES_N}p"; fi
fi

if [[ "$RUN_AGE" == 1 ]]; then
    age_port=25200
    for rtt in 30 80 150; do
        latency_ms="$(awk -v rtt="$rtt" 'BEGIN {printf "%.1f",rtt/2}')"
        for loss in 1 5; do
            label="age-rtt${rtt}-loss${loss}"
            ZLINK_UDP_SIMULATOR_LATENCY_MS="$latency_ms" \
            ZLINK_UDP_SERVER_METRICS="$JOB/csv/server-${label}.csv" \
            ZLINK_UDP_SERVER_AGE_CSV="$JOB/load-${label}-raw.csv" \
                "$BUILD/zlink_udp_server" "$age_port" "$PROTOCOL" "$KEY" 60 >"$JOB/logs/server-${label}.log" 2>&1 & age_server=$!
            sleep 2
            "$BUILD/udp_load_client" --ports "127.0.0.1:$age_port" --clients 1 --duration 65 --ramp-seconds 1 \
                --idle-percent 0 --hz20-percent 0 --hz60-percent 100 --unreliable-bytes 64 --reliable-bytes 256 --reliable-ms 1000 \
                --sim-rtt-ms "$rtt" --sim-loss-percent "$loss" --csv "$JOB/csv/client-${label}.csv" \
                >"$JOB/logs/client-${label}.log" 2>&1 & age_client=$!
            sample_processes "$label" "$JOB/csv/process-${label}.csv" 1 "${AVAILABLE_CPUS[${#AVAILABLE_CPUS[@]}-1]}" "$age_server" "$age_client" & age_sampler=$!
            wait "$age_client"
            wait "$age_sampler"
            kill -INT "$age_server" 2>/dev/null || true; wait "$age_server" || true
            python3 - "$JOB/load-${label}-raw.csv" "$JOB/load-${label}.csv" "$rtt" "$loss" <<'PYAGE'
import csv, math, sys
src, dst, rtt, loss = sys.argv[1:]
rows=[]
with open(src, newline='') as f:
    for row in csv.DictReader(f):
        if float(row['elapsed_s']) >= 6:
            rows.append(int(row['state_age_us']))
rows.sort()
def percentile(p):
    if not rows: return ''
    return rows[math.ceil(p*len(rows))-1]
with open(dst,'w',newline='') as f:
    w=csv.writer(f); w.writerow(['rtt_ms','loss_percent','samples','state_age_p95_us','state_age_p99_us'])
    w.writerow([rtt,loss,len(rows),percentile(.95),percentile(.99)])
PYAGE
            ((age_port+=1))
        done
    done
fi

echo "END $(date -Is)" | tee -a "$STATE_LOG"
