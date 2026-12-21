#!/usr/bin/env bash
# ===========================================================================
# collect_slave_data.sh - 子ラズパイ (Slave) の録画データ回収スクリプト
#
# 撮影中は各ラズパイのローカルに保存し、撮影終了後にこのスクリプトで
# Slave 側の .raw ファイルを回収して Master 側とのペアを確認します。
# ===========================================================================
set -euo pipefail

SLAVE_HOST=""
REMOTE_DIR=""
LOCAL_DIR="./recordings_slave"
MASTER_DIR=""
SSH_USER=""
SSH_PORT="22"

usage() {
    cat <<EOF
Usage: $(basename "$0") --slave-host <IP_OR_HOST> --remote-dir <DIR> [OPTIONS]

Required:
  --slave-host <host>   子ラズパイ (Slave) の IP またはホスト名
  --remote-dir <dir>    Slave 側の録画保存ディレクトリ

Options:
  --local-dir <dir>     回収先ローカルディレクトリ (default: ${LOCAL_DIR})
  --master-dir <dir>    Master 側のディレクトリ (指定するとペアの過不足を検証)
  --user <username>     SSH ユーザー名 (省略時は現在のSSH設定を使用)
  --ssh-port <port>     SSH ポート (default: ${SSH_PORT})
  -h, --help            このヘルプを表示

Example:
  ./scripts/collect_slave_data.sh \\
    --slave-host 192.168.1.52 \\
    --user pi \\
    --remote-dir ~/recordings_slave \\
    --local-dir ./recordings_slave \\
    --master-dir ./recordings_master
EOF
    exit 0
}

while [ $# -gt 0 ]; do
    case "$1" in
        --slave-host) SLAVE_HOST="${2:-}"; shift 2 ;;
        --remote-dir) REMOTE_DIR="${2:-}"; shift 2 ;;
        --local-dir)  LOCAL_DIR="${2:-}"; shift 2 ;;
        --master-dir) MASTER_DIR="${2:-}"; shift 2 ;;
        --user)       SSH_USER="${2:-}"; shift 2 ;;
        --ssh-port)   SSH_PORT="${2:-}"; shift 2 ;;
        -h|--help)    usage ;;
        *)
            echo "[ERROR] Unknown option: $1" >&2
            exit 1
            ;;
    esac
done

if [ -z "$SLAVE_HOST" ] || [ -z "$REMOTE_DIR" ]; then
    echo "[ERROR] --slave-host と --remote-dir は必須です。-h でヘルプを確認してください。" >&2
    exit 1
fi

TARGET="$SLAVE_HOST"
if [ -n "$SSH_USER" ]; then
    TARGET="${SSH_USER}@${SLAVE_HOST}"
fi

mkdir -p "$LOCAL_DIR"

REMOTE_SPEC="${TARGET}:${REMOTE_DIR%/}/"
echo "[INFO] Fetching Slave .raw files from ${REMOTE_SPEC} -> ${LOCAL_DIR}/"

if command -v rsync &>/dev/null; then
    rsync -avz --progress \
        -e "ssh -p ${SSH_PORT}" \
        --include='*.raw' \
        --exclude='*' \
        "$REMOTE_SPEC" "${LOCAL_DIR%/}/"
else
    echo "[WARN] rsync が見つからないため scp にフォールバックします。"
    scp -P "$SSH_PORT" "${TARGET}:${REMOTE_DIR%/}/*.raw" "${LOCAL_DIR%/}/"
fi

SLAVE_COUNT=$(find "$LOCAL_DIR" -maxdepth 1 -type f -name '*.raw' | wc -l)
echo "[INFO] Local Slave .raw files: ${SLAVE_COUNT}"

if [ -n "$MASTER_DIR" ]; then
    if [ ! -d "$MASTER_DIR" ]; then
        echo "[WARN] Master directory not found: ${MASTER_DIR}" >&2
        exit 1
    fi

    echo ""
    echo "=== Stereo Pair Verification ==="
    MATCHED=0
    MISSING_SLAVE=0
    MISSING_MASTER=0

    shopt -s nullglob
    for mfile in "${MASTER_DIR%/}"/*.raw; do
        fname=$(basename "$mfile")
        if [ -f "${LOCAL_DIR%/}/${fname}" ]; then
            MATCHED=$((MATCHED + 1))
        else
            echo "[MISSING ON SLAVE] ${fname}"
            MISSING_SLAVE=$((MISSING_SLAVE + 1))
        fi
    done

    for sfile in "${LOCAL_DIR%/}"/*.raw; do
        fname=$(basename "$sfile")
        if [ ! -f "${MASTER_DIR%/}/${fname}" ]; then
            echo "[MISSING ON MASTER] ${fname}"
            MISSING_MASTER=$((MISSING_MASTER + 1))
        fi
    done
    shopt -u nullglob

    echo "Matched pairs     : ${MATCHED}"
    echo "Missing on Slave  : ${MISSING_SLAVE}"
    echo "Missing on Master : ${MISSING_MASTER}"

    if [ "$MISSING_SLAVE" -gt 0 ] || [ "$MISSING_MASTER" -gt 0 ]; then
        exit 2
    fi
fi
