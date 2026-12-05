#!/usr/bin/env bash
set -euo pipefail

echo "AgentOS artifact environment"
echo "timestamp_utc=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
echo "uname=$(uname -a)"
echo "cwd=$(pwd)"
echo

if command -v lscpu >/dev/null 2>&1; then
  lscpu
else
  echo "lscpu unavailable"
fi

echo
echo "compiler:"
${CC:-cc} --version | sed -n '1,4p'

echo
echo "make:"
make --version | sed -n '1,2p'

echo
echo "memory:"
if [ -r /proc/meminfo ]; then
  sed -n '1,8p' /proc/meminfo
else
  echo "/proc/meminfo unavailable"
fi
