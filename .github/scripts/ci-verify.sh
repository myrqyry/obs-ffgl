#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
[[ "${TARGET:?}" == linux-x86_64 && "${OBS_VERSION:?}" == 32.2.0 &&
   "${MODULE:?}" == obs-ffgl && "${PUBLIC_NAME:?}" == obs-ffgl ]]
export PYTHONDONTWRITEBYTECODE=1
if [[ "${GITHUB_ACTIONS:-}" == true ]]; then
    sudo apt-get install -y --no-install-recommends libglew-dev patch
fi
exec python3 "${OBS_CI_ENGINE_ROOT:?Pinned shared engine required}/scripts/standard_linux.py" "$root"
