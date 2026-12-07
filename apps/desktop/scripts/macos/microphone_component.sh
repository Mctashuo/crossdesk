#!/bin/bash -p
set -euo pipefail
export PATH=/usr/bin:/bin:/usr/sbin:/sbin
umask 022

fail() { echo "CrossDesk microphone: ${*}" >&2; exit 1; }

# Check each component, including dangling links, before following a path.
check_path() {
    local path="${1}"
    [[ ${path} == /* && ${path}/ != *'/../'* && ${path}/ != *'/./'* && ${path} != *//* ]] ||
        fail "expected a clean absolute path: ${path}"
    while [[ -n ${path} ]]; do
        [[ ! -L ${path} ]] || fail "symlink: ${path}"
        path="${path%/*}"
    done
}

# A writable parent would let another user exchange a checked destination for
# a symlink between validation and the privileged mkdir/chmod/rename.
check_parent() {
    local path="${1}" owner mode
    check_path "${path}"
    [[ -z ${root} ]] || return 0
    while [[ -n ${path} ]]; do
        if [[ -e ${path} ]]; then
            read -r owner mode <<< "$(stat -f '%u %Lp' "${path}")"
            [[ ${owner} == 0 && ${mode} =~ ^[0-7]+$ ]] && (( (8#${mode} & 022) == 0 )) ||
                fail "unsafe directory permissions: ${path}"
        fi
        path="${path%/*}"
    done
}

check_tree() {
    local link
    check_path "${1}"
    if [[ -e ${1} ]]; then
        [[ -d ${1} ]] || fail "expected directory: ${1}"
        link="$(find -P "${1}" -type l -print -quit)" || fail "cannot inspect ${1}"
        [[ -z ${link} ]] || fail "symlink: ${link}"
    fi
}

# coreaudiod loads the driver as _coreaudiod: every entry must be readable
# (directories searchable) and none writable by other users.
readable_tree() {
    local entry
    entry="$(find -P "${1}" \( ! -perm -o=r -o -type d ! -perm -o=x -o -perm -o=w \) -print -quit)" ||
        fail "cannot inspect ${1}"
    [[ -z ${entry} ]]
}

version() {
    local value
    [[ -f ${1}/Contents/Info.plist ]] || fail "missing Info.plist: ${1}"
    value="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "${1}/Contents/Info.plist")" &&
        [[ ${value} =~ ^[0-9]+$ ]] || fail "invalid build number: ${1}"
    printf '%s\n' "${value}"
}

change_owner() {
    if [[ -n ${root} ]]; then
        echo "test: chown ${*}"
    else
        chown "${@}"
    fi
}

restart_audio() {
    if [[ -n ${root} ]]; then
        echo "test: killall coreaudiod"
        return
    fi
    local old current attempt
    old="$(pgrep -xo coreaudiod || true)"
    killall coreaudiod || return 1
    for ((attempt=0; attempt<=10; attempt++)); do
        current="$(pgrep -xo coreaudiod || true)"
        [[ -n ${current} && ${current} != "${old}" ]] && return 0
        if (( attempt < 10 )); then sleep 1; fi
    done
    echo "coreaudiod did not restart within 10 seconds" >&2
    return 1
}

cleanup() {
    if [[ -n ${staging} && -d ${staging} ]]; then find -P "${staging}" -depth -delete; fi
    unlink "${lock}"
}

script="${BASH_SOURCE[0]}"
if [[ ${script} != /* ]]; then script="$(pwd -P)/${script#./}"; fi
check_path "${script}"
root="${CROSSDESK_MIC_TEST_ROOT-}"
if [[ -n ${root} ]]; then
    check_path "${root}"
    [[ ${root} != / && ${root} != */ && -d ${root} ]] || fail "invalid test root"
    [[ ! "${root}/Library" -ef /Library ]] || fail "test root aliases the live Library"
elif [[ -n ${CROSSDESK_MIC_TEST_ROOT+x} ]]; then
    fail "empty test root"
fi

hal="${root}/Library/Audio/Plug-Ins/HAL"
driver="${hal}/CrossDeskMicrophone.driver"
socket_dir="${root}/Library/Application Support/CrossDesk/Microphone"
case "${1:-}" in
    status)
        [[ ${#} == 1 ]] || fail "usage: status"
        check_tree "${driver}"
        if [[ -d ${driver} ]] && installed_version="$(version "${driver}")"; then
            echo "installed ${installed_version}"
        else
            echo missing
        fi
        exit 0 ;;
    install) [[ ${#} == 2 ]] || fail "usage: install <app path>" ;;
    uninstall) [[ ${#} == 1 || ${#} == 2 ]] || fail "usage: uninstall [app path]" ;;
    *) fail "expected install, uninstall or status" ;;
esac
[[ "$(id -u)" == 0 ]] || fail "root required"

check_parent "${hal}"
check_parent "${socket_dir%/*}"
mkdir -p "${hal}"
# shlock also recovers a lock whose owning process has exited.
lock="${hal}/.crossdesk-microphone.lock"
check_path "${lock}"
shlock -p "${$}" -f "${lock}" || fail "another component operation is running"
staging=""
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
check_tree "${driver}"
check_tree "${socket_dir}"

if [[ ${1} == uninstall ]]; then
    for path in "${driver}" "${socket_dir}"; do
        if [[ -d ${path} ]]; then find -P "${path}" -depth -delete; fi
    done
    restart_audio
    exit 0
fi

app="${2%/}"
source_driver="${app}/Contents/Resources/CrossDeskMicrophone.driver"
check_tree "${source_driver}"
new_version="$(version "${source_driver}")"
installed_version=""
if [[ -d ${driver} ]]; then installed_version="$(version "${driver}")" || installed_version=""; fi
mkdir -p "${socket_dir}"
chmod 0755 "${socket_dir}"
change_owner -h _coreaudiod "${socket_dir}"
if [[ ${new_version} == "${installed_version}" ]] && readable_tree "${driver}"; then exit 0; fi

# A pkg runs its own signed copy of the helper from its Scripts directory.
# In the app the helper is nested code under Contents/MacOS.
helper="${app}/Contents/MacOS/crossdesk_microphone_helper"
if [[ ${script%/*} != "${app}/Contents/Resources" ]]; then
    packaged_helper="${script%/*}/crossdesk_microphone_helper"
    check_path "${packaged_helper}"
    if [[ -f ${packaged_helper} ]]; then helper="${packaged_helper}"; fi
fi
check_path "${helper}"
staging="$(mktemp -d "${hal}/.CrossDeskMicrophone.XXXXXXXX")"
candidate="${staging}/CrossDeskMicrophone.driver"
ditto --noacl "${source_driver}" "${candidate}"
check_tree "${candidate}"
[[ "$(version "${candidate}")" == "${new_version}" ]] || fail "staged version changed"
# coreaudiod reads the driver as _coreaudiod, whatever the source permissions were.
chmod -R u+rwX,go+rX,go-w,a-s "${candidate}"
change_owner -R root:wheel "${candidate}"
if [[ -d ${driver} ]]; then
    "${helper}" exchange "${candidate}" "${driver}"
else
    "${helper}" publish "${candidate}" "${driver}"
fi

# A failed reload must remain retryable by the app's same-version installer.
if ! restart_audio; then
    if [[ -d ${candidate} ]]; then
        "${helper}" exchange "${candidate}" "${driver}"
    else
        "${helper}" publish "${driver}" "${candidate}"
    fi
    fail "audio restart failed; restored previous installation"
fi
