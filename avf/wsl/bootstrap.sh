#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Prepare an Ubuntu 24.04 (WSL2) host for the macOS-DroidVM kernel pipeline, following its CI
# (.github/actions/host and the "kernel" job of .github/workflows/image.yml), then fetch the build
# environment and sources. Start it as root inside WSL; every step skips what is already there.
#
#   wsl -d Ubuntu-24.04 -u root -- bash /path/to/bootstrap.sh [host|env|all]
#
# The pipeline must not run as root: its AppleClang Docker image creates a user with the caller's UID
# (useradd fails for 0) and runs Darling as that user on the workspace bind mount, which therefore must
# be outside /root. So "host" (as root) creates the user $BUILDER (UID 1000) and $DD_ROOT (default
# /opt/darwindroid) owned by it, and the Python and build steps run as $BUILDER. Keep $DD_ROOT on the WSL ext4
# disk, not /mnt/c: the trees need case sensitivity and many small-file writes. The toolchain records
# absolute paths, so the tree cannot move once built.
set -euo pipefail

DD_ROOT=${DD_ROOT:-/opt/darwindroid}
BUILDER=${BUILDER:-builder}
MACOS_DROIDVM_COMMIT=524d27bf57ae92375aa39e3a81e11727c08973ff
LLVM_VERSION=21
JOBS=${JOBS:-$(nproc)}
STEP=${1:-all}     # host | env | all (python and build run as $BUILDER)

export DEBIAN_FRONTEND=noninteractive
WS="$DD_ROOT/macOS-DroidVM"
lock() { python3 -c "import json; print(' '.join(json.load(open('$WS/configs/env.lock.json'))$1))"; }

# Run this script's STEP as the build user (from a copy it can read).
as_builder() {
  if [ "$(id -u)" -ne 0 ]; then "$1"; return; fi
  install -m 755 -o "$BUILDER" -g "$BUILDER" "${BASH_SOURCE[0]}" "$DD_ROOT/bootstrap.sh"
  runuser -u "$BUILDER" -- env DD_ROOT="$DD_ROOT" JOBS="$JOBS" HOME="/home/$BUILDER" bash "$DD_ROOT/bootstrap.sh" "$1"
}

host() {
  [ "$(id -u)" -eq 0 ] || { echo "host: run as root" >&2; exit 1; }
  # Ubuntu 24.04 lets AppArmor refuse unprivileged user namespaces (unshare -r: mkapfs in apfs-add-volumes.py).
  sysctl -qw kernel.apparmor_restrict_unprivileged_userns=0 2>/dev/null || true
  apt-get update -q
  apt-get install -y -q wget curl ca-certificates gnupg lsb-release software-properties-common git python3 sudo >/dev/null
  if ! command -v clang-$LLVM_VERSION >/dev/null; then
    wget -qO /tmp/llvm.sh https://apt.llvm.org/llvm.sh
    bash /tmp/llvm.sh "$LLVM_VERSION" >/dev/null
  fi
  # Docker runs the Darling container AppleClang's tools live in (setup-env.py toolchain); install it before
  # the user so its group exists.
  id -u "$BUILDER" >/dev/null 2>&1 || useradd -m -u 1000 -s /bin/bash "$BUILDER"
  # make-data-seed.sh and the loop/APFS steps use sudo.
  echo "$BUILDER ALL=(ALL) NOPASSWD:ALL" > "/etc/sudoers.d/$BUILDER"
  chmod 440 "/etc/sudoers.d/$BUILDER"
  mkdir -p "$DD_ROOT"
  chown "$BUILDER:$BUILDER" "$DD_ROOT"
  if [ ! -d "$WS/.git" ]; then
    runuser -u "$BUILDER" -- git init -q "$WS"
    runuser -u "$BUILDER" -- git -C "$WS" remote add origin https://github.com/Droid-VM/macOS-DroidVM.git
  fi
  runuser -u "$BUILDER" -- git -C "$WS" fetch -q --depth 1 origin "$MACOS_DROIDVM_COMMIT"
  runuser -u "$BUILDER" -- git -C "$WS" checkout -q --detach FETCH_HEAD
  # The lock's apt packages (docker.io among them). linux-headers-$(uname -r) does not exist for the WSL
  # kernel; only apfs.ko needs it.
  # shellcheck disable=SC2046
  apt-get install -y -q $(lock "['host']['apt']") >/dev/null
  usermod -aG docker "$BUILDER"
  command -v uv >/dev/null || curl -LsSf https://astral.sh/uv/install.sh | env UV_INSTALL_DIR=/usr/local/bin sh >/dev/null
  systemctl enable --now docker >/dev/null 2>&1 || service docker start >/dev/null 2>&1 || true
  docker info >/dev/null
  echo "host ready"
}

# Python 3.14 (the lock's) in a venv whose python3 the scripts pick up through PATH.
pyenv() {
  if [ ! -x "$DD_ROOT/venv/bin/python3" ]; then
    uv python install 3.14 >/dev/null
    uv venv -q --python 3.14 "$DD_ROOT/venv"
  fi
  # shellcheck disable=SC2046
  VIRTUAL_ENV="$DD_ROOT/venv" uv pip install -q --python "$DD_ROOT/venv/bin/python3" $(lock "['host']['python']['pip']")
  echo "python ready"
}

envsetup() {
  docker info >/dev/null   # the docker group must be in effect for $BUILDER
  export PATH="$DD_ROOT/venv/bin:/usr/lib/llvm-$LLVM_VERSION/bin:$PATH"
  cd "$WS"
  python3 scripts/setup-env.py toolchain --jobs "$JOBS"
  python3 scripts/setup-env.py x12377 --jobs "$JOBS"
  python3 scripts/setup-env.py sources --part kernel --jobs "$JOBS"
  python3 scripts/setup-env.py sources --part inputs --jobs "$JOBS"
  echo "build environment ready: $WS"
}

case $STEP in
  host) host ;;
  pyenv) as_builder pyenv ;;
  envsetup) as_builder envsetup ;;
  env) as_builder pyenv; as_builder envsetup ;;
  all) host; as_builder pyenv; as_builder envsetup ;;
  *) echo "usage: $0 [host|env|all]" >&2; exit 1 ;;
esac
