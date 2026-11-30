#!/usr/bin/env bash
# Install or stage sendspin_speaker on an RK3308 Linux board (systemd or Buildroot SysVinit).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

BIN_PATH=""
PREFIX=""
INIT_MODE="auto"   # auto | systemd | sysv | userdata
DRY_RUN=0
ENABLE_SERVICE=1

usage() {
    cat <<EOF
Usage: $0 --bin /path/to/sendspin_speaker [options]

Options:
  --bin PATH          Path to compiled sendspin_speaker binary (required)
  --prefix DIR        Stage files under DIR instead of / (for packaging or dry validation)
  --init MODE         Init system target: auto | systemd | sysv | userdata (default: auto)
  --no-enable         Install files without enabling/starting service
  --dry-run           Print actions without writing files
  -h, --help          Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --bin) BIN_PATH="${2:-}"; shift 2 ;;
        --prefix) PREFIX="${2:-}"; shift 2 ;;
        --init) INIT_MODE="${2:-auto}"; shift 2 ;;
        --no-enable) ENABLE_SERVICE=0; shift ;;
        --dry-run) DRY_RUN=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Unknown option: $1" >&2; usage; exit 1 ;;
    esac
done

if [[ -z "${BIN_PATH}" || ! -f "${BIN_PATH}" ]]; then
    echo "Error: --bin must point to an existing sendspin_speaker binary" >&2
    exit 1
fi

run() {
    if [[ "${DRY_RUN}" -eq 1 ]]; then
        printf '[dry-run]'
        printf ' %q' "$@"
        printf '\n'
    else
        "$@"
    fi
}

if [[ "${INIT_MODE}" == "auto" ]]; then
    if [[ -d /run/systemd/system ]] && command -v systemctl >/dev/null 2>&1; then
        INIT_MODE="systemd"
    else
        INIT_MODE="sysv"
    fi
fi

if [[ "${INIT_MODE}" == "userdata" ]]; then
    BASE="${PREFIX}/userdata/sendspin"
    run install -d -m 0755 "${BASE}"
    run install -m 0755 "${BIN_PATH}" "${BASE}/sendspin_speaker"
    run install -m 0755 "${SCRIPT_DIR}/S90sendspin-speaker" "${BASE}/S90sendspin-speaker"
    run install -m 0644 "${SCRIPT_DIR}/asound.conf.rk3308.example" "${BASE}/asound.conf.rk3308.example"
    if [[ ! -f "${BASE}/sendspin-speaker.env" ]]; then
        run install -m 0644 "${SCRIPT_DIR}/sendspin-speaker.env.example" "${BASE}/sendspin-speaker.env"
    fi
    echo "Installed self-contained RK3308 bundle into ${BASE}"
    echo "Start with: SENDSPIN_BIN=${BASE}/sendspin_speaker SENDSPIN_ENV=${BASE}/sendspin-speaker.env ${BASE}/S90sendspin-speaker start"
    exit 0
fi

BIN_DST="${PREFIX}/usr/local/bin/sendspin_speaker"
ENV_DST="${PREFIX}/etc/default/sendspin-speaker"
ALSA_EX_DST="${PREFIX}/etc/asound.conf.sendspin.example"

run install -d -m 0755 "$(dirname "${BIN_DST}")" "$(dirname "${ENV_DST}")"
run install -m 0755 "${BIN_PATH}" "${BIN_DST}"
run install -m 0644 "${SCRIPT_DIR}/asound.conf.rk3308.example" "${ALSA_EX_DST}"

if [[ ! -f "${ENV_DST}" ]]; then
    run install -m 0644 "${SCRIPT_DIR}/sendspin-speaker.env.example" "${ENV_DST}"
    echo "Installed initial env config: ${ENV_DST} (edit SENDSPIN_URL, CLIENT_ID, CHANNEL_ROLE)"
else
    echo "Preserving existing env config: ${ENV_DST}"
fi

case "${INIT_MODE}" in
    systemd)
        UNIT_DIR="${PREFIX}/etc/systemd/system"
        run install -d -m 0755 "${UNIT_DIR}"
        run install -m 0644 "${SCRIPT_DIR}/sendspin-speaker.service" "${UNIT_DIR}/sendspin-speaker.service"
        if [[ -z "${PREFIX}" && "${ENABLE_SERVICE}" -eq 1 && -x "$(command -v systemctl || true)" ]]; then
            run systemctl daemon-reload
            run systemctl enable sendspin-speaker.service
            echo "Enabled sendspin-speaker.service. Edit ${ENV_DST} then run: systemctl restart sendspin-speaker"
        else
            echo "Staged systemd unit under '${PREFIX:-/}'."
        fi
        ;;
    sysv)
        INIT_DIR="${PREFIX}/etc/init.d"
        run install -d -m 0755 "${INIT_DIR}"
        run install -m 0755 "${SCRIPT_DIR}/S90sendspin-speaker" "${INIT_DIR}/S90sendspin-speaker"
        echo "Installed SysVinit script: ${INIT_DIR}/S90sendspin-speaker"
        ;;
    *)
        echo "Error: invalid --init mode '${INIT_MODE}' (expected auto|systemd|sysv|userdata)" >&2
        exit 1
        ;;
esac
