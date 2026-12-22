#!/bin/sh
# Builds ember.so inside an official MariaDB image, against that server's own headers (../Dockerfile).
#   build.sh deps         install the compiler and the server's plugin headers
#   build.sh so OUT       compile ember.c into OUT/mariadb-MAJOR.MINOR/ember.so, with OUT/mariadb-MAJOR.MINOR/VERSION
#                         holding the server's version; EXTRA_CFLAGS adds compiler flags.
# The headers come from MariaDB's repository's development packages, pinned to the image's version.
set -eu

case $1 in
deps)
	apt-get update
	apt-get install -y --no-install-recommends gcc libc6-dev libmariadb-dev="$MARIADB_VERSION"
	# 10.11 ships the server's plugin headers only with the embedded server's package
	[ -e /usr/include/mariadb/server/mysql/plugin_audit.h ] ||
		apt-get install -y --no-install-recommends libmariadbd-dev="$MARIADB_VERSION"
	rm -rf /var/lib/apt/lists/*
	;;
so)
	version=$(mariadbd --version | sed -n 's/.* Ver \([0-9]*\.[0-9]*\.[0-9]*\).*/\1/p')
	out=$2/mariadb-${version%.*}
	mkdir -p "$out"
	cd "$(dirname "$0")"
	gcc -std=gnu11 -shared -fPIC -O2 -DMYSQL_DYNAMIC_PLUGIN -Wall -Wextra ${EXTRA_CFLAGS:-} \
		-isystem /usr/include/mariadb/server -o "$out/ember.so" ember.c -ldl
	echo "mariadb $version" > "$out/VERSION"
	;;
*)
	echo "usage: build.sh deps | so OUT" >&2
	exit 2
	;;
esac
