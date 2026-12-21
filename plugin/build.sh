#!/bin/sh
# Builds ember.so inside an official MariaDB or MySQL image, against that server's own headers (../Dockerfile).
#   build.sh deps         install the compiler and the server's plugin headers
#   build.sh so OUT       compile ember.c into OUT/FLAVOR-MAJOR.MINOR/ember.so, with OUT/FLAVOR-MAJOR.MINOR/VERSION
#                         holding the server's version; EXTRA_CFLAGS adds compiler flags.
# MariaDB's headers are C and come from its repository's development packages, pinned to the image's version.
# MySQL's are C++ server headers that no package ships, so they come from the server's source at the image's
# version tag; plugin.h needs mysql_version.h and my_config.h, which a configured source tree generates, and the
# plugin uses nothing those macros change.
set -eu

src=/usr/src/mysql

if command -v mariadbd >/dev/null; then
	flavor=mariadb server=mariadbd
else
	flavor=mysql server=mysqld
fi
version=$($server --version | sed -n 's/.* Ver \([0-9]*\.[0-9]*\.[0-9]*\).*/\1/p')

case $1 in
deps)
	if [ $flavor = mariadb ]; then
		apt-get update
		apt-get install -y --no-install-recommends gcc libc6-dev libmariadb-dev="$MARIADB_VERSION"
		# 10.11 ships the server's plugin headers only with the embedded server's package
		[ -e /usr/include/mariadb/server/mysql/plugin_audit.h ] ||
			apt-get install -y --no-install-recommends libmariadbd-dev="$MARIADB_VERSION"
		rm -rf /var/lib/apt/lists/*
	else
		microdnf install -y gcc gcc-c++ git-core openssl-devel
		microdnf clean all
		git clone -q --depth 1 --filter=blob:none --sparse --branch "mysql-$version" \
			https://github.com/mysql/mysql-server.git $src
		cd $src
		git sparse-checkout set --no-cone /include/ /libbinlogevents/ '/libs/**/*.h' '/sql/**/*.h' \
			'/components/**/*.h' '/mysys/*.h' '/strings/*.h' /MYSQL_VERSION
		rm -rf .git
		mkdir gen
		printf '#define MYSQL_VERSION_ID %d%02d%02d\n#define MYSQL_SERVER_VERSION "%s"\n' \
			$(echo "$version" | tr . ' ') "$version" > gen/mysql_version.h
		: > gen/my_config.h
	fi
	;;
so)
	out=$2/$flavor-${version%.*}
	mkdir -p "$out"
	cd "$(dirname "$0")"
	flags="-shared -fPIC -O2 -DMYSQL_DYNAMIC_PLUGIN -Wall -Wextra ${EXTRA_CFLAGS:-}"
	if [ $flavor = mariadb ]; then
		gcc -std=gnu11 $flags -isystem /usr/include/mariadb/server -o "$out/ember.so" ember.c -ldl
	else
		g++ -x c++ -std=c++17 $flags -isystem $src/gen -isystem $src -isystem $src/include -isystem $src/libs \
			-isystem $src/libbinlogevents/export -isystem $src/libbinlogevents/include -o "$out/ember.so" ember.c -ldl
	fi
	echo "$flavor $version" > "$out/VERSION"
	;;
*)
	echo "usage: build.sh deps | so OUT" >&2
	exit 2
	;;
esac
