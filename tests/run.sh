#!/bin/sh
# Run the pinned runtime's vectors against the server with ember.so installed by install.sh.
set -eu
export PATH="/runtime/bin:$PATH"
exec python3 "$(dirname "$0")/runner.py" /runtime/proto/vectors/db-mysql.json
