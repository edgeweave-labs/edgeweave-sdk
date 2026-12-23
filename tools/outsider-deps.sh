#!/bin/sh
# System packages for the SDK's outsider route (Debian 13 and Ubuntu 24.04).
#
# Single source: the README tells a newcomer to run this file, and
# .github/workflows/outsider-route.yml runs the same file, so the installed
# list can never drift apart. Must run as root:
#   sudo tools/outsider-deps.sh
set -eu
if [ "$(id -u)" -ne 0 ]; then
  echo "run as root: sudo $0" >&2
  exit 1
fi
if [ -r /etc/os-release ]; then
  # shellcheck disable=SC1091
  . /etc/os-release
else
  echo "cannot tell this Linux apart (/etc/os-release is missing)" >&2
  exit 1
fi
case "${ID:-}-${VERSION_ID:-}" in
  debian-13|ubuntu-24.04) ;;
  *)
    echo "this script knows Debian 13 and Ubuntu 24.04 only (saw ${ID:-?} ${VERSION_ID:-?})" >&2
    exit 1
    ;;
esac
export DEBIAN_FRONTEND=noninteractive
apt-get update
# build-essential brings gcc, g++ and make (and libc6-dev, so gcc finds its
# headers); python3-pil is Pillow; the fonts draw CJK text in pictures.
apt-get install -y build-essential git python3 python3-pil fonts-noto-cjk fonts-liberation ca-certificates
python3 --version
