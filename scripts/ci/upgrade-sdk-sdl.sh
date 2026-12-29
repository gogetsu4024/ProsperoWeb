#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Replace SDL2 in an installed ps5-payload-sdk with one that can use the
# console's 120 Hz output (scripts/ps5/sdl). The bundle's SDL2 always runs at
# 60 Hz. Sources and options are those of the bundle's own package
# (pacbrew-repo SDL2/PKGBUILD), pinned, plus our patches.
#
#   scripts/ci/upgrade-sdk-sdl.sh [--dry-run]
#
# Environment:
#   PS5_PAYLOAD_SDK  install location  (/opt/ps5-payload-sdk)
#   JOBS             parallel jobs     (nproc)
#
# Needs git, curl, cmake, make, clang and lld.
set -euo pipefail

DRY=0
[[ "${1:-}" == "--dry-run" ]] && DRY=1

SDL_REPO="https://github.com/ps5-payload-dev/SDL.git"
SDL_COMMIT="ee4c47dc0d617b3bc8f35108f9956baf228a1322"
# pacbrew-repo v0.41.1
PACBREW_COMMIT="2e8bfaaa878392ae673c1fa07837cad1e9f8584b"
PACBREW_PATCH="0001-ps5-opengl-opengles-and-vulkan-through-mesa.patch"
PACBREW_SHA256="f75c88884aeeea620a11f63f97f19332aad4ce553ecf5b93fd53fc2ce10f2db3"

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
export PS5_PAYLOAD_SDK="${PS5_PAYLOAD_SDK:-/opt/ps5-payload-sdk}"
LIB="${PS5_PAYLOAD_SDK}/target/user/homebrew/lib/libSDL2.a"
MARKER="120 Hz output configured"

log() { printf '[sdk-sdl] %s\n' "$*"; }
die() { printf '[sdk-sdl] error: %s\n' "$*" >&2; exit 1; }

[[ -f "${LIB}" ]] || die "no SDL2 at ${LIB}; install the SDK bundle first"
if grep -aq "${MARKER}" "${LIB}"; then
    log "already installed"
    exit 0
fi
if (( DRY )); then
    log "would build SDL ${SDL_COMMIT:0:12} with ${PACBREW_PATCH} and scripts/ps5/sdl/*.patch into ${PS5_PAYLOAD_SDK}"
    exit 0
fi

WORK="$(mktemp -d "${RUNNER_TEMP:-/tmp}/sdksdl.XXXXXX")"
trap 'rm -rf -- "${WORK}"' EXIT

log "fetching SDL ${SDL_COMMIT:0:12}"
git init -q "${WORK}/SDL"
git -C "${WORK}/SDL" fetch -q --depth 1 "${SDL_REPO}" "${SDL_COMMIT}"
git -C "${WORK}/SDL" checkout -q FETCH_HEAD
curl -fsSL --retry 3 -o "${WORK}/${PACBREW_PATCH}" \
    "https://raw.githubusercontent.com/ps5-payload-dev/pacbrew-repo/${PACBREW_COMMIT}/SDL2/${PACBREW_PATCH}"
echo "${PACBREW_SHA256}  ${WORK}/${PACBREW_PATCH}" | sha256sum --check --quiet - \
    || die "checksum mismatch for ${PACBREW_PATCH}"
for patch in "${WORK}/${PACBREW_PATCH}" "${ROOT}"/scripts/ps5/sdl/*.patch; do
    log "applying $(basename "${patch}")"
    git -C "${WORK}/SDL" apply "${patch}"
done

log "building"
(
    # The SDK's environment script is not written for `set -u`.
    set +u
    # shellcheck disable=SC1091
    source "${PS5_PAYLOAD_SDK}/toolchain/prospero.sh"
    set -u
    "${CMAKE}" -DCMAKE_BUILD_TYPE=Release -DSDL_OPENGL=YES -DSDL_OPENGLES=YES \
        -DSDL_VULKAN=YES -DSDL_LOADSO=YES -B "${WORK}/build" -S "${WORK}/SDL"
    "${MAKE}" -C "${WORK}/build" -j"${JOBS:-$(nproc)}"
) > "${WORK}/build.log" 2>&1 || { tail -40 "${WORK}/build.log" >&2; die "build failed"; }

# install-ps5-sdk.sh leaves the SDK owned by root.
SUDO=()
[[ -w "$(dirname "${LIB}")" ]] || SUDO=(sudo)
"${SUDO[@]}" env DESTDIR="${PS5_PAYLOAD_SDK}/target" make -C "${WORK}/build" install > "${WORK}/install.log" 2>&1 \
    || { tail -40 "${WORK}/install.log" >&2; die "install failed"; }
grep -aq "${MARKER}" "${LIB}" || die "the installed SDL2 lacks the 120 Hz patch"
log "installed into ${PS5_PAYLOAD_SDK}"
