#!/usr/bin/env bash
# Runs ON THE HOST (WSL). Copies the QNX build of tg_gate and tg_inversion into the
# QEMU target, runs scripts/inversion_ab.sh there, and saves everything it prints
# under results/inversion/<timestamp>/ (results/ is not committed).
# Environment: TG_SSH (default root@localhost), TG_SSH_PORT (2222),
#              TG_REMOTE_DIR (/tmp/tickguard), TG_BUILD (build/qnx-x86_64),
#              plus CPU / REPEAT / EXTRA, which are passed through to the target.
set -euo pipefail

repo="$(cd "$(dirname "$0")/.." && pwd)"
target="${TG_SSH:-root@localhost}"
port="${TG_SSH_PORT:-2222}"
remote="${TG_REMOTE_DIR:-/tmp/tickguard}"
build="${TG_BUILD:-$repo/build/qnx-x86_64}"
out="$repo/results/inversion/$(date +%Y%m%d-%H%M%S)"

run_ssh() { ssh -p "$port" -o BatchMode=yes "$target" "$@"; }

for file in "$build/tg_gate" "$build/tg_inversion"; do
    [ -x "$file" ] || { echo "missing $file: build the qnx-x86_64 preset first" >&2; exit 1; }
done

mkdir -p "$out"
run_ssh "mkdir -p $remote"
# Plain cat over ssh: needs nothing on the target beyond a shell.
for file in "$build/tg_gate" "$build/tg_inversion" "$repo/scripts/inversion_ab.sh"; do
    name="$(basename "$file")"
    run_ssh "cat > $remote/$name && chmod +x $remote/$name" < "$file"
done

echo "running on $target:$remote (takes about $(( ${REPEAT:-3} * 2 * 5 )) s)"
set +e
run_ssh "CPU=${CPU:-1} REPEAT=${REPEAT:-3} EXTRA='${EXTRA:-}' sh $remote/inversion_ab.sh" | tee "$out/output.txt"
rc=${PIPESTATUS[0]}
set -e
echo "saved $out/output.txt (exit $rc)"
exit "$rc"
