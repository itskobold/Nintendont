#!/bin/bash
# Build Nintendont with the versions its README pins (devkitARM r53-1, devkitPPC r35-1,
# libogc 1.8.23-1, unpacked in .toolchain/root), in an x86-64 Debian container with make and zip (.toolchain/Dockerfile, image nintendont-build).
set -e
cd "$(dirname "$0")/.."
docker run --rm --platform linux/amd64 -v "$PWD":/src -v "$PWD/.toolchain/root/opt/devkitpro":/opt/devkitpro -w /src \
  -e DEVKITPRO=/opt/devkitpro -e DEVKITARM=/opt/devkitpro/devkitARM -e DEVKITPPC=/opt/devkitpro/devkitPPC \
  nintendont-build bash -c "export PATH=/opt/devkitpro/devkitARM/bin:/opt/devkitpro/devkitPPC/bin:/opt/devkitpro/tools/bin:\$PATH; make ${1:-forced}"
