# Ember sensor for MariaDB

An audit plugin, `ember.so`, that reports every statement as it completes (source `db`) and every login and change
of user (source `db_session`). It runs standalone or with the optional host agent. In both modes the audit callback
only submits to a bounded local queue, without waiting. The sender extracts observations and seals the original
events before signing and uploading them. The cluster and each database keep their own activity.

Supported servers: MariaDB 10.11 and 11.4 on Linux amd64 (glibc).

## Get the installer

Download `ember-mariadb-linux-amd64.tar.gz` and `SHA256SUMS` from the same
[release](https://github.com/cloudproud/ember.mariadb/releases). In an empty directory:

```shell
sha256sum -c SHA256SUMS
tar -xzf ember-mariadb-linux-amd64.tar.gz
```

The bundle includes the sender (`libember_native.so`) and one plugin per supported server. `install.sh` selects
the plugin by major.minor version. It warns if the server patch version differs from the plugin's
`VERSION` file. No runtime download is needed on the database host.

## Build and test from source

Use GNU Make, curl, sha256sum, tar and Docker with BuildKit and Linux amd64 support. Run from this repository:

```shell
make build                                # installer and both plugins in data/mariadb/
make build MARIADB_IMAGES=mariadb:10.11   # replace the bundle with one server only
make package                              # build all and archive in data/dist/
make lint test                            # default: mariadb:11.4
make test MARIADB_IMAGE=mariadb:10.11
make test-all                             # MariaDB 10.11 and 11.4
```

`make runtime` runs automatically. It verifies the [Ember runtime](https://github.com/cloudproud/ember.runtime/releases)
assets pinned by `runtime.version` and `runtime.sha256` and installs them in `data/runtime/`. Use
`make runtime-update VERSION=vX.Y.Z` to update the pin and commit both lock files. Set `RUNTIME_SOURCE` to the
absolute path of a local release directory to use its files instead of downloading them.

`make test` installs the plugin in a fresh server, checks the runtime's `db-mysql.json` vectors with `ember listen`,
exercises unavailable agent sockets, then checks signed standalone enrollment and sealed captures against a local
receiver, and opens the evidence of synthetic statements to check what redaction leaves in it. Set `EMBER_DUMP=1` to
print submissions. Pull requests test the default server. Pushes to `main` and
adapter tags (`v*`, independent of the runtime version) test every server before a tagged release can publish.

For a live smoke test, use a dedicated test cluster key and check the cluster's activity on the test platform:

```shell
make smoke EMBER_KEY_FILE=/etc/ember/test.key EMBER_NODE=shop-db
```

The key is mounted read-only. `SMOKE_NETWORK` defaults to `host`; `EMBER_ADDRESSES` overrides `127.0.0.1:3306`;
`EMBER_API_URL` sets `ember_api_url`.

## Install

### Standalone

Allow outbound HTTPS to the edge API in the connection key (or `EMBER_API_URL`). New keys default to
`https://edge.lab.ember.cloudproud.io`.

Copy the bundle to the host. Store the connection key for the `database_cluster` node in a file readable only by
the server user (`mysql`, mode `0600`). Configure every normalized address services use to connect so their
requests can be joined to statements. As root:

```shell
EMBER_KEY_FILE=/etc/ember/cluster.key EMBER_NODE=shop-db \
  EMBER_ADDRESSES=10.0.0.5:3306,unix:/run/mysqld/mysqld.sock ./install.sh
```

To reach another edge API than the key names, add `EMBER_API_URL=https://edge.example.com`: it becomes
`ember_api_url`. The installer puts both libraries in `plugin_dir`. Restart the server. One sender thread enrolls,
batches and sends for all sessions. The server needs outbound HTTPS access to the edge API. An unreadable key or
unavailable sender does not switch to the agent. Restart after changing the key file. In containers, configure the
path at image build time and mount the key read-only at runtime, never copy the key into an image.

### With a host agent

Omit the standalone settings and run as root:

```shell
./install.sh
```

It reads the server's version from `mariadbd --version`, copies the matching
`ember.so` and `libember_native.so` into `plugin_dir` and writes `ember.cnf` into its configuration directory
(`/etc/mysql/conf.d`, `/etc/my.cnf.d` or `/etc/mysql/mariadb.conf.d`):

```ini
[mysqld]
plugin_load_add = ember.so
loose-ember-socket = /run/ember/ember.sock
```

Then restart the server. `EMBER_SOCKET`, `EMBER_PLUGIN_DIR` and `EMBER_CONF_DIR` override the socket, the plugin
directory and the configuration directory. A server that cannot load the plugin logs it and starts without it.

Update the agent first: this version needs an agent built with Ember runtime 0.7.0 or later. An older one drops the
sensor's session events.

In the agent's configuration, the server is a cluster:

```toml
[[cluster]]
name = "shop-db"
engine = "mariadb"
socket_dir = "/run/ember/shop-db"
uids = [999]                           # the server's user
addresses = ["10.0.0.5:3306", "unix:/run/mysqld/mysqld.sock"]
```

and the server must reach `ember.sock` in that directory as `ember_socket`.

Redaction rules and the identity key belong in that file too, at the top level ([Redaction](#redaction)).

### In a container image

```Dockerfile
FROM mariadb:11.4
COPY data/mariadb/ /tmp/ember/
RUN /tmp/ember/install.sh && rm -rf /tmp/ember
```

```shell
docker run -v /run/ember/shop-db:/run/ember ... my-mariadb
```

The official images run the server as uid 999.

## Settings

Read at startup only; no session can change them.

| `my.cnf` | default | |
|---|---|---|
| `ember_key_file` | empty | standalone: absolute path to the connection key, not the key itself |
| `ember_node` | empty | standalone: database cluster name |
| `ember_addresses` | empty | standalone: comma-separated normalized server addresses |
| `ember_api_url` | empty | standalone: edge API URL replacing the connection key's (empty: the key's) |
| `ember_redact` | empty | standalone: redaction rules, separated by commas or spaces ([Redaction](#redaction)) |
| `ember_identity_key_file` | empty | standalone: absolute path to the identity key, not the key itself |
| `ember_socket` | `/run/ember/ember.sock` | the agent's cluster socket, used only with all standalone settings empty |
| `ember_capture_limit` | `65536` | statement bytes captured (at most 196608); longer statements are cut, their full size kept |
| `ember_enabled` | `ON` | `OFF` keeps the plugin loaded but silent |

Prefix them with `loose-` (as `install.sh` does) so that the server still starts if the plugin cannot load.

## Redaction

Redaction runs in the sender, inside the server's process, before anything is hashed, sealed or sent. A removed literal
becomes `'[redacted]'`; the rest of the statement stays.

**By default** these are removed from the sealed evidence:

- literals of columns with a secret name: one that contains `pass`, `pwd`, `secret`, `token`, `api_key`, `private_key`,
  `access_key`, `credential`, `signature`, `authorization`, `cookie`, `session`, `jwt` or `cvv`, for example, also when
  they are the argument of a function (`user_pass = MD5('…')`);
- passwords a statement sets: `IDENTIFIED BY '…'`, `IDENTIFIED VIA … USING '…'`, `SET PASSWORD = PASSWORD('…')`;
- secrets inside another literal: secret fields of a JSON document, the password in a URL, `token=…` in a query or
  connection string.

A column named `value` is not secret by its name.

**Your own rules** name more, as `query.COLUMN`:

```shell
EMBER_REDACT='query.value query.card_* !query.session_count' \
  EMBER_KEY_FILE=/etc/ember/cluster.key EMBER_NODE=shop-db EMBER_ADDRESSES=10.0.0.5:3306 ./install.sh
```

| rule | removes |
|---|---|
| `query.value` | literals compared with, assigned to or inserted into a column `value`, of any table |
| `query.card_*` | the same for every column whose name starts with `card_` |
| `query.$*` | literals without a column: function arguments, select lists, `LIMIT`, an `INSERT` without a column list |
| `query` | every literal |
| `session.user` | the user name of a login |
| `!query.session_count` | nothing: it keeps a column a default or an earlier rule removes |

Case does not matter and the last matching rule wins. A rule sees the column's name only, not its table, and removes a
literal before Ember learns from it, so detection no longer sees that field: name what you need, not everything.

Add a rule for these, which the defaults do not remove:

- **Secrets without a column:** `AES_ENCRYPT(name, 'key')`, an `INSERT` without a column list, `INSERT … SELECT '…'`,
  `SELECT '…' AS password`. Use `query.$*`, or `?` placeholders, whose values are never reported.
- **Free text** holding a secret without its name before it (`Bearer …`): name its column.
- **Other column names**, such as `pin` or `card_number`.

**Identity key.** With `EMBER_IDENTITY_KEY_FILE=/etc/ember/identity.key` (32 to 1024 bytes, readable only by the server
user) the account and the client's address are sent as HMACs under a key Ember never receives. The user name in a login
stays unless `session.user` is a rule.

Invalid rules or an unreadable key stop the sender, never the server; the error log says so. Restart the server after a
change.

With a host agent the statement goes to the agent on the same host over its Unix socket, and the agent redacts it: set
`redact = ["query.value"]` and `identity_key_file` in its configuration. Setting `ember_redact` or
`ember_identity_key_file` in the server selects standalone mode.

## Checking it

```sql
SHOW PLUGINS;                                -- ember | ACTIVE | AUDIT
SHOW GLOBAL STATUS LIKE 'Ember%';            -- Ember_sent, Ember_dropped
```

`Ember_sent` counts accepted local submissions, not remote acknowledgments. Check the cluster's instance and
activity in Ember to confirm delivery. In standalone mode a full queue or a failed sender counts as a local drop.

The error log has a line at most once a minute while submissions are dropped, with the reason (`No such file or
directory`: the agent's socket is missing; `Resource temporarily unavailable`: the agent is behind).

## What the sensor reports

Each statement's text (cut to `ember_capture_limit`), its error code, the default database, the account, the
client's address and the connection id, and for each login its user name, outcome and connection id:

- The account is its user name only (`shop`, not `shop@%`).
- Prepared statements arrive with their `?` placeholders, never the parameter values, and a bulk execution is one
  statement. Preparing reports nothing unless it fails, as for a syntax error or a missing table.
- Literals of secret-named columns (`user_pass = '…'`) and passwords a statement sets (`IDENTIFIED BY '…'`) are replaced
  with `[redacted]` before the statement is sealed. Other literals stay in the sealed evidence unless a
  [rule](#redaction) removes them.
- The SQL that procedures, functions and triggers run is part of the statement that called them, not reported
  separately.
- A failed change of user names the user it asked for, not the database.
- MariaDB does not expose the client's program name, the rows a statement affected or returned, the database a failed
  login asked for, or the authentication plugin of a login.
