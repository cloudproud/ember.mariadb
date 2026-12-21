#!/bin/sh
# Installs Ember's database sensor into the MariaDB or MySQL server of this machine or image (README.md): finds the
# server's flavor and version, copies the ember.so built for them (FLAVOR-MAJOR.MINOR/ember.so next to this script)
# into the server's plugin_dir and writes a configuration snippet that loads it. Run as root, then restart the server.
#
# Settings (environment):
#   EMBER_SOCKET      the cluster's agent socket (default /run/ember/ember.sock)
#   EMBER_KEY_FILE    standalone: absolute path to the connection key on the server
#   EMBER_NODE        standalone: name of the database cluster
#   EMBER_ADDRESSES   standalone: comma-separated normalized addresses clients use
#   EMBER_API_URL     standalone: the edge API URL, replacing the connection key's (default: the key's)
#   EMBER_PLUGIN_DIR  the server's plugin_dir (default: the server's own setting)
#   EMBER_CONF_DIR    where ember.cnf goes (default: the first of /etc/mysql/conf.d, /etc/my.cnf.d and
#                     /etc/mysql/mariadb.conf.d that exists)
set -eu

here=$(cd "$(dirname "$0")" && pwd)
socket=${EMBER_SOCKET:-/run/ember/ember.sock}

fail() {
	echo "ember: $*" >&2
	exit 1
}

case "${EMBER_KEY_FILE:-}${EMBER_NODE:-}${EMBER_ADDRESSES:-}${EMBER_API_URL:-}$socket" in
*\"* | *\'* | *\\* | *[[:cntrl:]]*) fail "settings must not contain quotes, backslashes or control characters" ;;
esac
if [ -n "${EMBER_KEY_FILE:-}${EMBER_NODE:-}${EMBER_ADDRESSES:-}${EMBER_API_URL:-}" ]; then
	[ -z "${EMBER_SOCKET:-}" ] || fail "use either standalone settings or EMBER_SOCKET"
	case "${EMBER_KEY_FILE:-}" in
	/*) ;;
	*) fail "standalone requires an absolute EMBER_KEY_FILE" ;;
	esac
	case "${EMBER_NODE:-}" in
	'' | *[!A-Za-z0-9_.-]*) fail "standalone requires EMBER_NODE (letters, digits, dot, underscore or dash)" ;;
	esac
	[ "${#EMBER_NODE}" -le 64 ] || fail "EMBER_NODE too long"
	[ -n "${EMBER_ADDRESSES:-}" ] || fail "standalone requires EMBER_ADDRESSES"
	settings="loose-ember-key-file = \"$EMBER_KEY_FILE\"
loose-ember-node = \"$EMBER_NODE\"
loose-ember-addresses = \"$EMBER_ADDRESSES\""
	[ -z "${EMBER_API_URL:-}" ] || settings="$settings
loose-ember-api-url = \"$EMBER_API_URL\""
else
	settings="loose-ember-socket = \"$socket\""
fi

if command -v mariadbd >/dev/null; then
	server=mariadbd
elif command -v mysqld >/dev/null; then
	server=mysqld
else
	fail "no mariadbd or mysqld on PATH"
fi
banner=$($server --version)
case $banner in
*MariaDB*) flavor=mariadb ;;
*) flavor=mysql ;;
esac
version=$(echo "$banner" | sed -n 's/.* Ver \([0-9]*\.[0-9]*\.[0-9]*\).*/\1/p')
[ -n "$version" ] || fail "cannot read the server's version from: $banner"
build=$flavor-${version%.*}

so=$here/$build/ember.so
[ -f "$so" ] || fail "no ember.so for $flavor $version (looked for $so; built: $(cd "$here" && ls -d */ 2>/dev/null |
	tr -d / | tr '\n' ' '))"
built=$(cat "$here/$build/VERSION")
if [ "$built" != "$flavor $version" ]; then
	echo "ember: warning: ember.so was built against $built, the server is $flavor $version;" \
		"rebuild it against this version if the server refuses to load it" >&2
fi

plugin_dir=${EMBER_PLUGIN_DIR:-$($server --verbose --help 2>/dev/null | awk '$1 == "plugin-dir" { print $2 }')}
[ -d "$plugin_dir" ] || fail "cannot find the server's plugin_dir (set EMBER_PLUGIN_DIR)"

conf_dir=${EMBER_CONF_DIR:-}
if [ -z "$conf_dir" ]; then
	for dir in /etc/mysql/conf.d /etc/my.cnf.d /etc/mysql/mariadb.conf.d; do
		if [ -d $dir ]; then
			conf_dir=$dir
			break
		fi
	done
fi
[ -d "$conf_dir" ] || fail "cannot find a configuration directory the server reads (set EMBER_CONF_DIR)"

install -m 0644 "$here/libember_native.so" "$so" "$plugin_dir/"
# `loose-`: a server that cannot load the plugin logs it and starts without the sensor instead of refusing to start.
cat > "$conf_dir/ember.cnf" <<EOF
# Ember's database sensor (written by install.sh). Settings are read at startup only.
[mysqld]
plugin_load_add = ember.so
$settings
EOF
chmod 0644 "$conf_dir/ember.cnf"

echo "ember: installed $plugin_dir/ember.so ($built), libember_native.so and $conf_dir/ember.cnf."
echo "ember: restart the server to load it (systemctl restart $flavor, or restart its container)."
