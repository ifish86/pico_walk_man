#!/bin/sh
# Run the host-side unit tests for the pure-logic modules. One command, no deps
# beyond gcc and make.
set -e
cd "$(dirname "$0")"
exec make -s run
