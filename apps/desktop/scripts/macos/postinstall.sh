#!/bin/bash
[[ ${3:-} == / ]] || exit 0
scripts="$(cd -- "$(dirname -- "${0}")" && pwd -P)" || exit 0
"${scripts}/autostart_postinstall.sh" "${@}"
"${scripts}/microphone_component.sh" install "${2%/}/CrossDesk.app" ||
    echo "CrossDesk microphone component installation failed (exit ${?})." >&2
exit 0
