#!/usr/bin/env bash
# Rebuild the direction model from scratch:
#   synthetic recordings -> features (C++) -> training + quantization (Python) -> C++ header.
# Usage: tools/train/build_model.sh [BUILD_DIR]   (default: build/linux-release)
# Needs python3 with numpy (see tools/train/requirements.txt).
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
bin="${1:-$root/build/linux-release}"
work="$root/results/model"
mkdir -p "$work" "$root/docs"

"$bin/tg_gen" --seed 1 --events 300000 --output "$work/train.l2bin"
"$bin/tg_gen" --seed 2 --events 300000 --output "$work/test.l2bin"
"$bin/tg_gen" --seed 3 --events 300000 --signal-strength 0 --output "$work/noise.l2bin"
for name in train test noise; do
  "$bin/tg_features" --input "$work/$name.l2bin" --output "$work/$name.csv"
done

python3 "$root/tools/train/train_model.py" \
  --train "$work/train.csv" --test "$work/test.csv" --noise "$work/noise.csv" \
  --header "$root/include/tickguard/model/model_weights.hpp" \
  --golden "$root/tests/data/model_golden.csv" \
  --report "$root/docs/model_report.txt"
