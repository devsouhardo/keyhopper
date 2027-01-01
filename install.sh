#!/bin/sh
# Install keyhopper into ~/.local/bin.
#   ./install.sh           both sides (this machine can send and receive)
#   ./install.sh sender    only `keyhopper` (the machine whose keyboard you use)
#   ./install.sh receiver  only `keyhopper-recv` (the machine you type on)
set -e
cd "$(dirname "$0")"

case "${1:-both}" in
  sender)   files="keyhopper" ;;
  receiver) files="keyhopper-recv" ;;
  both)     files="keyhopper keyhopper-recv" ;;
  *) echo "usage: $0 [sender|receiver|both]" >&2; exit 2 ;;
esac
make all
mkdir -p "$HOME/.local/bin"
for f in $files; do
  install -m 755 "build/$f" "$HOME/.local/bin/$f"
  echo "installed ~/.local/bin/$f"
done
