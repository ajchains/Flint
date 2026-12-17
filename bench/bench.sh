#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd -- "${SCRIPT_DIR}/.." && pwd)"

DISK_DEV=""
MIN_GIB=16
MAX_GIB=0                    # 0 = full inset free region; e.g. 20 to cap region size
BUILD_DIR="${REPO_ROOT}/build/bench"
DISTS_LIST="uniform zipf"
FASTER_DIR=""
FASTER_LOOP_DEV=""
FASTER_MNT_DIR=""
THREADS_LIST="1 2 4 8"
WORKLOADS_LIST="0 1 2 3"
REPS=3
DO_TRIM=0
DRY_RUN=0
CONFIRM_DEV=""
MACHINE_NAME="$(hostname -s)"

# Populated by resolve_free_space()
ENGINE_DEV=""
ENGINE_BASE_LBA=0
ENGINE_NLBA=0
ENGINE_LBA_SIZE=0
FREE_START_BYTES=0
FREE_SIZE_BYTES=0

usage() {
  cat <<USAGE
Usage: sudo $0 --disk /dev/nvmeXnY [options]
  --disk DEV                       NVMe namespace containing unallocated GPT space
  --dists "uniform zipf"           Space-separated key distributions (default: "uniform zipf")
  --min-gib N                      Minimum contiguous free space required (default: 16)
  --max-gib N                      Optional cap on region size in GiB (0 = no cap)
  --build-dir DIR                  Directory containing ycsb_faster & ycsb_engine
  --faster-dir DIR                 Scratch directory for FASTER baseline storage
  --threads "1 2 4"                Space-separated thread counts
  --workloads "0 1"                Space-separated FASTER Workload enum integers
  --reps N                         Repetitions per configuration (default: 3)
  --trim                           Bounded blkdiscard on the resolved range before each Flint run
  --dry-run                        Print disk layout + resolved LBA plan and exit (no key files needed)
  --i-understand-this-erases DEV   Non-interactive confirmation matching --disk
USAGE
  exit 1
}

resolve_free_space() {
  local disk_dev="$1"
  local min_gib="$2"
  local max_gib="$3"
  local disk="${disk_dev#/dev/}"

  if [[ ! -b "$disk_dev" || "$disk" != nvme* || "$disk" == *p* ]]; then
    echo "[error] expected an NVMe namespace like /dev/nvme0n1 (not a partition)" >&2
    exit 1
  fi

  local ng_dev="/dev/ng${disk#nvme}"
  if [[ ! -c "$ng_dev" ]]; then
    echo "[error] NVMe generic char device ${ng_dev} not found" >&2
    exit 1
  fi

  if ! command -v parted >/dev/null 2>&1; then
    echo "[error] parted is required (install via: sudo apt install parted)" >&2
    exit 1
  fi

  local pt_type
  pt_type=$(parted -sm "$disk_dev" unit B print 2>/dev/null | awk -F: 'NR==2 {print $6}')
  if [[ "$pt_type" != "gpt" ]]; then
    echo "[error] ${disk_dev} partition table is '${pt_type:-none}', expected 'gpt'" >&2
    exit 1
  fi

  local min_bytes=$(( min_gib * 1024 * 1024 * 1024 ))
  local mib=$(( 1024 * 1024 ))
  local best

  best=$(parted -sm "$disk_dev" unit B print free | awk -F: -v min_b="$min_bytes" '
    NR > 2 && $5 ~ /^free/ {
      gsub(/B$/, "", $2); gsub(/B$/, "", $3); gsub(/B$/, "", $4);
      start = $2 + 0; end_inc = $3 + 0; size = $4 + 0;
      if (size >= min_b && size > best_size) {
        best_size = size; best_start = start; best_end_excl = end_inc + 1;
      }
    }
    END {
      if (best_size > 0) printf "%.0f %.0f %.0f\n", best_start, best_end_excl, best_size;
    }
  ')

  if [[ -z "$best" ]]; then
    echo "[error] no contiguous unallocated region >= ${min_gib} GiB found on ${disk_dev}" >&2
    echo "        Leave unallocated space on the drive first (e.g. via GParted) and re-run." >&2
    exit 1
  fi

  local raw_start raw_end_excl raw_size
  read -r raw_start raw_end_excl raw_size <<< "$best"

  # Inset by 1 MiB on both edges and align to 1 MiB boundaries
  local safe_start=$(( ((raw_start + mib + mib - 1) / mib) * mib ))
  local safe_end_excl=$(( ((raw_end_excl - mib) / mib) * mib ))
  local safe_size=$(( safe_end_excl - safe_start ))

  if (( safe_size <= 0 )); then
    echo "[error] free region too small after 1 MiB safety padding" >&2
    exit 1
  fi

  if (( max_gib > 0 )); then
    local cap_bytes=$(( max_gib * 1024 * 1024 * 1024 ))
    if (( safe_size > cap_bytes )); then
      safe_size=$cap_bytes
    fi
  fi

  local lbs
  lbs=$(cat "/sys/block/${disk}/queue/logical_block_size")
  if (( safe_start % lbs != 0 || safe_size % lbs != 0 )); then
    echo "[error] aligned bounds are not multiples of logical_block_size (${lbs})" >&2
    exit 1
  fi

  ENGINE_DEV="$ng_dev"
  ENGINE_LBA_SIZE="$lbs"
  FREE_START_BYTES="$safe_start"
  FREE_SIZE_BYTES="$safe_size"
  ENGINE_BASE_LBA=$(( safe_start / lbs ))
  ENGINE_NLBA=$(( safe_size / lbs ))
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --disk) DISK_DEV="$2"; shift 2 ;;
    --dists) DISTS_LIST="$2"; shift 2 ;;
    --min-gib) MIN_GIB="$2"; shift 2 ;;
    --max-gib) MAX_GIB="$2"; shift 2 ;;
    --build-dir) BUILD_DIR="$2"; shift 2 ;;
    --faster-dir) FASTER_DIR="$2"; shift 2 ;;
    --threads) THREADS_LIST="$2"; shift 2 ;;
    --workloads) WORKLOADS_LIST="$2"; shift 2 ;;
    --reps) REPS="$2"; shift 2 ;;
    --trim) DO_TRIM=1; shift ;;
    --dry-run) DRY_RUN=1; shift ;;
    --i-understand-this-erases) CONFIRM_DEV="$2"; shift 2 ;;
    *) echo "[error] unknown flag: $1" >&2; usage ;;
  esac
done

[[ -n "$DISK_DEV" ]] || usage

if [[ $EUID -ne 0 ]]; then
  echo "[error] run with sudo (required for parted and /dev/ng* passthrough)" >&2
  exit 1
fi

resolve_free_space "$DISK_DEV" "$MIN_GIB" "$MAX_GIB"

DISK_NAME="$(basename "$DISK_DEV")"
NVME_MODEL=$(cat "/sys/block/${DISK_NAME}/device/model" 2>/dev/null | xargs || echo "unknown")
NVME_FW=$(cat "/sys/block/${DISK_NAME}/device/firmware_rev" 2>/dev/null | xargs || echo "unknown")

echo "=== Current GPT Layout (${DISK_DEV}) ==="
parted -s "$DISK_DEV" unit GiB print free

echo ""
echo "=== Resolved Benchmark Plan ==="
echo "  Disk:        ${DISK_DEV} (${NVME_MODEL}, fw ${NVME_FW})"
echo "  Passthrough: ${ENGINE_DEV}"
echo "  Byte Range:  [${FREE_START_BYTES}, $((FREE_START_BYTES + FREE_SIZE_BYTES))) ($((FREE_SIZE_BYTES / 1024 / 1024)) MiB)"
echo "  LBA Range:   [${ENGINE_BASE_LBA}, $((ENGINE_BASE_LBA + ENGINE_NLBA))) (${ENGINE_LBA_SIZE} B/LBA)"
echo "  Dists:       ${DISTS_LIST}"
echo "  Trim Range:  $([[ "$DO_TRIM" -eq 1 ]] && echo "yes (bounded blkdiscard)" || echo "no")"
echo "  Workloads:   ${WORKLOADS_LIST}"
echo "  Threads:     ${THREADS_LIST}"
echo "  Reps:        ${REPS}"

if [[ "$DRY_RUN" -eq 1 ]]; then
  echo "[dry-run] no bytes written. Exiting."
  exit 0
fi

# Destructive confirmation gate
if [[ "$CONFIRM_DEV" != "$DISK_DEV" ]]; then
  echo ""
  echo "WARNING: Raw NVMe writes will target ${ENGINE_DEV} LBAs ${ENGINE_BASE_LBA}..$((ENGINE_BASE_LBA + ENGINE_NLBA - 1))."
  read -r -p "Type '${DISK_DEV}' to confirm this unallocated region is safe to overwrite: " TYPED
  if [[ "$TYPED" != "$DISK_DEV" ]]; then
    echo "[aborted] confirmation mismatch." >&2
    exit 1
  fi
fi

# Re-resolve immediately before launch
resolve_free_space "$DISK_DEV" "$MIN_GIB" "$MAX_GIB"
export ENGINE_DEV ENGINE_BASE_LBA ENGINE_NLBA ENGINE_LBA_SIZE

BIN_FASTER="${BUILD_DIR}/ycsb_faster"
BIN_ENGINE="${BUILD_DIR}/ycsb_engine"
[[ -x "$BIN_FASTER" && -x "$BIN_ENGINE" ]] || {
  echo "[error] missing binaries in ${BUILD_DIR} (expected ycsb_faster and ycsb_engine)" >&2
  exit 1
}

if [[ "$DO_TRIM" -eq 1 ]] && ! command -v blkdiscard >/dev/null 2>&1; then
  echo "[error] --trim requested but blkdiscard is not installed" >&2
  exit 1
fi

DATE_TAG="$(date +%Y-%m-%d_%H%M%S)"
OUT_DIR="${REPO_ROOT}/bench/results/${MACHINE_NAME}/${DATE_TAG}"
mkdir -p "$OUT_DIR"
CSV_FILE="${OUT_DIR}/results.csv"
LOG_FILE="${OUT_DIR}/run.log"
ENV_FILE="${OUT_DIR}/env.json"

echo "engine,dist,workload_id,workload,threads,rep,ops_per_sec_per_thread,total_ops_per_sec" > "$CSV_FILE"

GIT_SHA=$(git -C "$REPO_ROOT" rev-parse HEAD 2>/dev/null || echo "uncommitted")
FASTER_SHA=$(git -C "${REPO_ROOT}/src/third_party/FASTER" rev-parse HEAD 2>/dev/null || echo "unknown")
CPU_MODEL=$(lscpu | awk -F: '/Model name/ {gsub(/^[ \t]+/, "", $2); print $2; exit}')
KERNEL=$(uname -r)

cat <<JSON > "$ENV_FILE"
{
  "timestamp": "$(date -Is)",
  "machine": "${MACHINE_NAME}",
  "kernel": "${KERNEL}",
  "cpu": "${CPU_MODEL}",
  "nvme_model": "${NVME_MODEL}",
  "nvme_firmware": "${NVME_FW}",
  "disk": "${DISK_DEV}",
  "ng_device": "${ENGINE_DEV}",
  "base_lba": ${ENGINE_BASE_LBA},
  "nlba": ${ENGINE_NLBA},
  "lba_size": ${ENGINE_LBA_SIZE},
  "dists": "${DISTS_LIST}",
  "git_sha": "${GIT_SHA}",
  "faster_sha": "${FASTER_SHA}"
}
JSON

cleanup_faster_loop() {
  if [[ -n "${FASTER_MNT_DIR:-}" ]]; then
    if mountpoint -q "$FASTER_MNT_DIR" 2>/dev/null; then
      umount "$FASTER_MNT_DIR" || true
    fi
    rmdir "$FASTER_MNT_DIR" 2>/dev/null || true
    FASTER_MNT_DIR=""
  fi
  if [[ -n "${FASTER_LOOP_DEV:-}" ]]; then
    wipefs -a "$FASTER_LOOP_DEV" >/dev/null 2>&1 || true
    losetup -d "$FASTER_LOOP_DEV" 2>/dev/null || true
    FASTER_LOOP_DEV=""
  fi
}

setup_faster_loop() {
  cleanup_faster_loop
  FASTER_MNT_DIR=$(mktemp -d /tmp/flint_faster_mnt.XXXXXX)
  FASTER_LOOP_DEV=$(losetup --find --show --direct-io=on --sector-size "$ENGINE_LBA_SIZE"     -o "$FREE_START_BYTES" --sizelimit "$FREE_SIZE_BYTES" "$DISK_DEV")
  mkfs.ext4 -F -q -E nodiscard "$FASTER_LOOP_DEV"
  mount -o noatime,nodiratime "$FASTER_LOOP_DEV" "$FASTER_MNT_DIR"
  mkdir -p "${FASTER_MNT_DIR}/storage"
  export FASTER_STORAGE_DIR="${FASTER_MNT_DIR}/storage"
}

trap cleanup_faster_loop EXIT INT TERM

workload_label() {
  case "$1" in
    0) echo "A_50_50" ;;
    1) echo "RMW_100" ;;
    2) echo "B_95_5" ;;
    3) echo "C_100_0" ;;
    *) echo "W_$1" ;;
  esac
}

run_one() {
  local engine="$1"
  local bin="$2"
  local dist="$3"
  local workload="$4"
  local threads="$5"
  local rep="$6"

  echo "--- [${engine}] dist=${dist} workload=${workload} threads=${threads} rep=${rep} ---" | tee -a "$LOG_FILE"

  if [[ "$engine" == "faster" ]]; then
    if [[ -n "$FASTER_DIR" ]]; then
      rm -rf "$FASTER_DIR"
      mkdir -p "$FASTER_DIR"
      export FASTER_STORAGE_DIR="$FASTER_DIR"
    else
      setup_faster_loop
    fi
  elif [[ "$DO_TRIM" -eq 1 ]]; then
    blkdiscard -o "$FREE_START_BYTES" -l "$FREE_SIZE_BYTES" "$DISK_DEV"
  fi

  local out rc
  set +e
  out=$(stdbuf -oL -eL "$bin" "$workload" "$threads" "$dist" "$dist" 2>&1 | tee -a "$LOG_FILE")
  rc=${PIPESTATUS[0]}
  set -e

  if [[ "$engine" == "faster" ]]; then
    if [[ -n "$FASTER_DIR" ]]; then
      rm -rf "$FASTER_DIR"
    else
      cleanup_faster_loop
    fi
  fi
  if [[ $rc -ne 0 ]]; then
    echo "[error] ${engine} exited with status ${rc} (dist=${dist} w=${workload} t=${threads} r=${rep})" | tee -a "$LOG_FILE" >&2
    return 1
  fi

  local per_thread
  per_thread=$(echo "$out" | awk '
    /ops\/second\/thread/ {
      for (i = 2; i <= NF; i++) {
        if ($i ~ /ops\/second\/thread/) val = $(i - 1)
      }
    }
    END { print val }
  ')

  if [[ -z "$per_thread" ]]; then
    echo "[warn] failed to parse ops/second/thread for ${engine} w=${workload} t=${threads} r=${rep}" >&2
    return 1
  fi

  local total
  total=$(awk -v p="$per_thread" -v t="$threads" 'BEGIN { printf "%.2f", p * t }')
  local wname; wname=$(workload_label "$workload")
  echo "${engine},${dist},${workload},${wname},${threads},${rep},${per_thread},${total}" >> "$CSV_FILE"
}

for dist in $DISTS_LIST; do
  for workload in $WORKLOADS_LIST; do
    for threads in $THREADS_LIST; do
      for rep in $(seq 1 "$REPS"); do
        run_one "faster" "$BIN_FASTER" "$dist" "$workload" "$threads" "$rep"
        run_one "flint"  "$BIN_ENGINE" "$dist" "$workload" "$threads" "$rep"
      done
    done
  done
done

if [[ -n "${SUDO_USER:-}" ]]; then
  chown -R "${SUDO_USER}:${SUDO_USER}" "${REPO_ROOT}/bench/results"
fi

echo "Done. Results saved to ${OUT_DIR}"
