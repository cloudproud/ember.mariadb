/*
 * Ember's database sensor for MariaDB and MySQL: an audit plugin that submits each top-level statement as it
 * completes (source `db`) and each connection attempt and change of user (source `db_session`) to a standalone
 * sender or the cluster's agent socket. It never blocks the server: sends
 * are non-blocking datagrams, and a missing, refusing or full socket drops the submission and counts it.
 *
 * One source for both flavors. MariaDB's plugin headers are C, so it builds as C; MySQL 8's include server C++
 * headers, so there it builds as C++, and this file keeps to the common subset of both languages.
 */
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <arpa/inet.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#include <mysql/plugin.h>
#include <mysql/plugin_audit.h>
#include "ember_db.h"

#ifdef MARIA_PLUGIN_INTERFACE_VERSION
#define EMBER_MARIADB 1
typedef char ember_bool;
typedef struct st_mysql_sys_var ember_sys_var;
typedef struct st_mysql_show_var ember_show_var;
#else
#define EMBER_MYSQL 1
#include <service_versions.h>
#include <mysql/components/services/mysql_connection_attributes_iterator.h>
#include <mysql/components/services/mysql_string.h>
#include <mysql/components/services/mysql_thd_attributes.h>
#include <mysql/components/services/registry.h>
#include <mysql/service_plugin_registry.h>
#include <mysql/service_security_context.h>
typedef bool ember_bool;
typedef SYS_VAR ember_sys_var;
typedef SHOW_VAR ember_show_var;
#endif

/* The largest datagram a sensor sends. */
#define MAX_SUBMISSION 196608
/* Every string field is cut to this many bytes (after UTF-8 replacement), at a sequence boundary. */
#define STR_LIMIT 512
/* Room for everything of an event but the statement text: at most 6 strings of STR_LIMIT and short fields. */
#define SMALL 4096

enum { ENCODING_PAIRS = 1, ENCODING_MYSQL = 5 };
enum { ORIGIN_CLIENT = 0, ORIGIN_SERVICE = 1 };

/* ---- settings and counters --------------------------------------------------------------------------------- */

static char *ember_socket;
static char *ember_key_file, *ember_node, *ember_addresses, *ember_api_url;
static EmberNative native;
static void *sender;
static bool standalone;
static unsigned long ember_capture_limit;
static ember_bool ember_enabled;

static unsigned long long sent, dropped, logged_dropped;
static long long logged_at;

static int fd = -1;
static struct sockaddr_un addr;
static socklen_t addr_len;

/* ---- protobuf writer --------------------------------------------------------------------------------------- */

/* An encoding into a fixed buffer; `over` is set once something does not fit, and nothing is written after that. */
typedef struct {
	unsigned char *b;
	size_t n, cap;
	bool over;
} ew;

static bool w_room(ew *w, size_t len)
{
	if (w->over || len > w->cap - w->n) {
		w->over = true;
		return false;
	}
	return true;
}

static void w_raw(ew *w, const void *p, size_t len)
{
	if (w_room(w, len)) {
		memcpy(w->b + w->n, p, len);
		w->n += len;
	}
}

static size_t varint_put(unsigned char *t, uint64_t v)
{
	size_t i = 0;
	while (v > 0x7f) {
		t[i++] = (unsigned char) (v | 0x80);
		v >>= 7;
	}
	t[i++] = (unsigned char) v;
	return i;
}

static size_t varint_len(uint64_t v)
{
	size_t i = 1;
	while (v > 0x7f) {
		v >>= 7;
		i++;
	}
	return i;
}

static void w_varint(ew *w, uint64_t v)
{
	unsigned char t[10];
	w_raw(w, t, varint_put(t, v));
}

static void w_tag(ew *w, uint32_t field, int wire)
{
	w_varint(w, (uint64_t) field << 3 | (uint64_t) wire);
}

static void w_uint(ew *w, uint32_t field, uint64_t v)
{
	if (v) {
		w_tag(w, field, 0);
		w_varint(w, v);
	}
}

/* Opens an embedded message: its length is reserved in 3 bytes (everything here is < 2^21) and fixed by w_close. */
static size_t w_open(ew *w, uint32_t field)
{
	w_tag(w, field, 2);
	size_t at = w->n;
	w_raw(w, "\0\0\0", 3);
	return at;
}

static void w_close(ew *w, size_t at)
{
	if (w->over) {
		return;
	}
	size_t len = w->n - at - 3;
	unsigned char t[10];
	size_t vn = varint_put(t, len);
	memmove(w->b + at + vn, w->b + at + 3, len);
	memcpy(w->b + at, t, vn);
	w->n = at + vn + len;
}

/* Length of the valid UTF-8 sequence at s, or 0 when its first byte starts none (as Go's utf8.DecodeRune). */
static size_t utf8_seq(const unsigned char *s, size_t n)
{
	unsigned char c = s[0];
	unsigned char lo = 0x80, hi = 0xbf;
	size_t len;
	if (c < 0x80) {
		return 1;
	} else if (c >= 0xc2 && c <= 0xdf) {
		len = 2;
	} else if (c >= 0xe0 && c <= 0xef) {
		len = 3;
		if (c == 0xe0) {
			lo = 0xa0;
		} else if (c == 0xed) {
			hi = 0x9f;
		}
	} else if (c >= 0xf0 && c <= 0xf4) {
		len = 4;
		if (c == 0xf0) {
			lo = 0x90;
		} else if (c == 0xf4) {
			hi = 0x8f;
		}
	} else {
		return 0;
	}
	if (n < len || s[1] < lo || s[1] > hi) {
		return 0;
	}
	for (size_t i = 2; i < len; i++) {
		if (s[i] < 0x80 || s[i] > 0xbf) {
			return 0;
		}
	}
	return len;
}

/* Writes a string field: each byte that is not part of valid UTF-8 becomes U+FFFD, cut to STR_LIMIT bytes. */
static void w_str(ew *w, uint32_t field, const char *str, size_t len)
{
	const unsigned char *s = (const unsigned char *) str;
	size_t out = 0, end = 0;
	if (!str || !len) {
		return;
	}
	while (end < len) {
		size_t k = utf8_seq(s + end, len - end);
		if (out + (k ? k : 3) > STR_LIMIT) {
			break;
		}
		out += k ? k : 3;
		end += k ? k : 1;
	}
	w_tag(w, field, 2);
	w_varint(w, out);
	if (!w_room(w, out)) {
		return;
	}
	unsigned char *d = w->b + w->n;
	for (size_t i = 0; i < end;) {
		size_t k = utf8_seq(s + i, end - i);
		if (!k) {
			*d++ = 0xef;
			*d++ = 0xbf;
			*d++ = 0xbd;
			i++;
		} else {
			memcpy(d, s + i, k);
			d += k;
			i += k;
		}
	}
	w->n += out;
}

static void w_cstr(ew *w, uint32_t field, const char *s)
{
	w_str(w, field, s, s ? strlen(s) : 0);
}

/* A KeyValue of a Part's pairs; an empty value omits the pair. */
static void w_pair(ew *w, const char *k, const char *v, size_t vn)
{
	if (!v || !vn) {
		return;
	}
	size_t at = w_open(w, 4);
	w_cstr(w, 1, k);
	w_str(w, 2, v, vn);
	w_close(w, at);
}

static void w_pair_num(ew *w, const char *k, long long v)
{
	char num[24];
	w_pair(w, k, num, (size_t) snprintf(num, sizeof num, "%lld", v));
}

/* Starts a Part: its name and encoding. */
static size_t w_part(ew *w, const char *name, int encoding)
{
	size_t at = w_open(w, 9);
	w_cstr(w, 1, name);
	w_uint(w, 3, (uint64_t) encoding);
	return at;
}

/* ---- submission -------------------------------------------------------------------------------------------- */

static long long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	return (long long) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Counts a dropped submission; logs at most once a minute, with the drops since the last log. */
static void drop(const char *why)
{
	unsigned long long n = __atomic_add_fetch(&dropped, 1, __ATOMIC_RELAXED);
	long long now = (long long) time(NULL), last = __atomic_load_n(&logged_at, __ATOMIC_RELAXED);
	if (now - last >= 60 && __atomic_compare_exchange_n(&logged_at, &last, now, false, __ATOMIC_RELAXED,
			__ATOMIC_RELAXED)) {
		unsigned long long before = __atomic_exchange_n(&logged_dropped, n, __ATOMIC_RELAXED);
		fprintf(stderr, "ember: dropped %llu submissions to %s since the last report: %s\n", n - before,
			standalone ? "standalone sender" : (ember_socket ? ember_socket : ""), why);
	}
}

/* Sends one datagram without blocking; a missing, refusing or full socket drops it (counted). */
static void submit(struct iovec *iov, int iov_len)
{
	struct msghdr msg;
	if (fd < 0) {
		drop(standalone ? "no sender" : (addr_len ? "no socket" : "invalid socket path"));
		return;
	}
	memset(&msg, 0, sizeof msg);
	if (!standalone) {
		msg.msg_name = &addr;
		msg.msg_namelen = addr_len;
	}
	msg.msg_iov = iov;
	msg.msg_iovlen = (size_t) iov_len;
	if (sendmsg(fd, &msg, MSG_DONTWAIT | MSG_NOSIGNAL) < 0) {
		drop(strerror(errno));
		return;
	}
	__atomic_add_fetch(&sent, 1, __ATOMIC_RELAXED);
}

/* A random UUIDv4 in canonical form; false when no randomness is available without waiting. */
static bool new_id(char out[37])
{
	static const char hex[] = "0123456789abcdef";
	unsigned char u[16];
	if (getrandom(u, sizeof u, GRND_NONBLOCK) != (ssize_t) sizeof u) {
		return false;
	}
	u[6] = (unsigned char) ((u[6] & 0x0f) | 0x40);
	u[8] = (unsigned char) ((u[8] & 0x3f) | 0x80);
	for (int i = 0, o = 0; i < 16; i++) {
		if (i == 4 || i == 6 || i == 8 || i == 10) {
			out[o++] = '-';
		}
		out[o++] = hex[u[i] >> 4];
		out[o++] = hex[u[i] & 15];
	}
	out[36] = 0;
	return true;
}

/* An IP address as the server wrote it, in canonical text (IPv4-mapped IPv6 as IPv4); empty when it is none. */
static void canonical_ip(const char *s, size_t n, char out[INET6_ADDRSTRLEN])
{
	char tmp[INET6_ADDRSTRLEN];
	unsigned char a[16];
	out[0] = 0;
	if (!s || !n || n >= sizeof tmp) {
		return;
	}
	memcpy(tmp, s, n);
	tmp[n] = 0;
	if (inet_pton(AF_INET, tmp, a) == 1) {
		inet_ntop(AF_INET, a, out, INET6_ADDRSTRLEN);
	} else if (inet_pton(AF_INET6, tmp, a) == 1) {
		static const unsigned char mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
		if (!memcmp(a, mapped, sizeof mapped)) {
			inet_ntop(AF_INET, a + 12, out, INET6_ADDRSTRLEN);
		} else {
			inet_ntop(AF_INET6, a, out, INET6_ADDRSTRLEN);
		}
	}
}

/* What the encoders need of an event; strings are not NUL-terminated unless noted. */
typedef struct {
	long long ts;
	unsigned long long connection;
	int error;
	const char *client; /* canonical, NUL-terminated */
	const char *principal_user, *principal_host;
	size_t principal_user_len, principal_host_len;
	bool principal; /* principal_user@principal_host, or the user alone without host */
	const char *program;
	size_t program_len;
	/* db */
	const char *query, *target;
	size_t query_len, target_len;
	/* db_session */
	const char *operation, *user, *database;
	size_t user_len, database_len;
} event;

static void w_principal(ew *w, const event *e)
{
	char buf[2 * STR_LIMIT + 2];
	size_t un = e->principal_user_len < STR_LIMIT ? e->principal_user_len : STR_LIMIT, n = un;
	if (!e->principal) {
		return;
	}
	memcpy(buf, e->principal_user, un);
	if (e->principal_host) {
		size_t hn = e->principal_host_len < STR_LIMIT ? e->principal_host_len : STR_LIMIT;
		buf[n++] = '@';
		memcpy(buf + n, e->principal_host, hn);
		n += hn;
	}
	w_str(w, 11, buf, n);
}

/* The fields every event ends with: client_address, principal and connection. */
static void w_tail(ew *w, const event *e)
{
	w_cstr(w, 10, e->client);
	w_principal(w, e);
	if (e->connection) {
		size_t at = w_open(w, 14);
		w_uint(w, 1, e->connection);
		w_close(w, at);
	}
}

/*
 * A `db` event: the statement text goes out of the server's own memory as the middle of three iovecs, so nothing
 * but the small fields around it is copied. `tail` holds what follows the text (the query part's last fields, then
 * the other parts and fields); `head` what precedes it, written last, once the lengths are known.
 */
static void submit_statement(const event *e)
{
	unsigned char head[128], tail[SMALL];
	ew h = {head, 0, sizeof head, false}, t = {tail, 0, sizeof tail, false};
	char id[37];
	size_t n = e->query_len < ember_capture_limit ? e->query_len : ember_capture_limit;

	if (!new_id(id)) {
		drop("no randomness for an id");
		return;
	}

	w_uint(&t, 6, e->query_len > n);
	w_uint(&t, 7, e->query_len);
	size_t query_tail = t.n;
	size_t part = w_part(&t, "result", ENCODING_PAIRS);
	w_pair_num(&t, "error", e->error);
	w_uint(&t, 8, ORIGIN_SERVICE);
	w_close(&t, part);
	if (e->program_len) {
		part = w_part(&t, "session", ENCODING_PAIRS);
		w_pair(&t, "program", e->program, e->program_len);
		w_close(&t, part);
	}
	w_tail(&t, e);
	w_str(&t, 18, e->target, e->target_len);
	if (t.over) {
		drop("event too large");
		return;
	}

	size_t fields = 2 + 36 + 1 + varint_len((uint64_t) e->ts) + 2 + 2; /* id, ts, source */
	size_t part_head = 2 + 5 + 2;                                      /* name, encoding */
	for (int pass = 0; pass < 2; pass++) {
		size_t data = n ? 1 + varint_len(n) + n : 0;
		size_t part_len = part_head + data + query_tail;
		size_t event_len = fields + 1 + varint_len(part_len) + part_len + (t.n - query_tail);
		if (pass == 0 && 2 + varint_len(event_len) + event_len > MAX_SUBMISSION) {
			n = 0; /* sent without the text, its size kept */
			continue;
		}
		w_raw(&h, "\x01", 1);
		w_tag(&h, 1, 2);
		w_varint(&h, event_len);
		w_tag(&h, 1, 2);
		w_varint(&h, 36);
		w_raw(&h, id, 36);
		w_uint(&h, 2, (uint64_t) e->ts);
		w_str(&h, 6, "db", 2);
		w_tag(&h, 9, 2);
		w_varint(&h, part_len);
		w_str(&h, 1, "query", 5);
		w_uint(&h, 3, ENCODING_MYSQL);
		if (n) {
			w_tag(&h, 5, 2);
			w_varint(&h, n);
		}
		break;
	}

	struct iovec iov[3];
	iov[0].iov_base = head;
	iov[0].iov_len = h.n;
	iov[1].iov_base = (void *) e->query;
	iov[1].iov_len = n;
	iov[2].iov_base = tail;
	iov[2].iov_len = t.n;
	submit(iov, 3);
}

/* A `db_session` event. */
static void submit_session(const event *e)
{
	unsigned char buf[SMALL];
	ew w = {buf, 0, sizeof buf, false};
	char id[37];

	if (!new_id(id)) {
		drop("no randomness for an id");
		return;
	}
	w_raw(&w, "\x01", 1);
	size_t ev = w_open(&w, 1);
	w_str(&w, 1, id, 36);
	w_uint(&w, 2, (uint64_t) e->ts);
	w_str(&w, 6, "db_session", 10);
	w_cstr(&w, 7, e->operation);
	size_t part = w_part(&w, "session", ENCODING_PAIRS);
	w_pair(&w, "user", e->user, e->user_len);
	w_pair(&w, "database", e->database, e->database_len);
	w_pair(&w, "program", e->program, e->program_len);
	w_close(&w, part);
	part = w_part(&w, "result", ENCODING_PAIRS);
	w_pair_num(&w, "error", e->error);
	w_uint(&w, 8, ORIGIN_SERVICE);
	w_close(&w, part);
	w_tail(&w, e);
	w_close(&w, ev);
	if (w.over) {
		drop("event too large");
		return;
	}
	struct iovec iov;
	iov.iov_base = buf;
	iov.iov_len = w.n;
	submit(&iov, 1);
}

/* ---- settings ---------------------------------------------------------------------------------------------- */

static MYSQL_SYSVAR_STR(socket, ember_socket, PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
	"The database cluster's agent socket", NULL, NULL, (char *) "/run/ember/ember.sock");
static MYSQL_SYSVAR_STR(key_file, ember_key_file, PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
	"Standalone sender's connection key file", NULL, NULL, (char *) "");
static MYSQL_SYSVAR_STR(node, ember_node, PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
	"Standalone database cluster name", NULL, NULL, (char *) "");
static MYSQL_SYSVAR_STR(addresses, ember_addresses, PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
	"Comma-separated server addresses for standalone enrollment", NULL, NULL, (char *) "");
static MYSQL_SYSVAR_STR(api_url, ember_api_url, PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
	"Standalone sender's edge API URL, replacing the connection key's", NULL, NULL, (char *) "");
static MYSQL_SYSVAR_ULONG(capture_limit, ember_capture_limit, PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
	"Statement bytes captured", NULL, NULL, 65536, 0, MAX_SUBMISSION, 0);
static MYSQL_SYSVAR_BOOL(enabled, ember_enabled, PLUGIN_VAR_READONLY | PLUGIN_VAR_OPCMDARG,
	"Submit statements and sessions", NULL, NULL, 1);
/* Per connection, not a server variable: the start of the statement running, in Unix ms (0: none seen). */
static MYSQL_THDVAR_ULONGLONG(start, PLUGIN_VAR_NOSYSVAR | PLUGIN_VAR_NOCMDOPT | PLUGIN_VAR_NOCMDARG,
	"Start of the running statement", NULL, NULL, 0, 0, ULLONG_MAX, 0);
#ifdef EMBER_MYSQL
/* MySQL: how many query events have started and not ended (a prepared statement's EXECUTE runs one inside its own). */
static MYSQL_THDVAR_UINT(depth, PLUGIN_VAR_NOSYSVAR | PLUGIN_VAR_NOCMDOPT | PLUGIN_VAR_NOCMDARG,
	"Query events running", NULL, NULL, 0, 0, UINT_MAX, 0);
/* MySQL: the running statement was submitted from its query event. */
static MYSQL_THDVAR_BOOL(submitted, PLUGIN_VAR_NOSYSVAR | PLUGIN_VAR_NOCMDOPT | PLUGIN_VAR_NOCMDARG,
	"Statement submitted", NULL, NULL, 0);
#endif

static ember_sys_var *ember_vars[] = {
	MYSQL_SYSVAR(key_file), MYSQL_SYSVAR(node), MYSQL_SYSVAR(addresses), MYSQL_SYSVAR(api_url),
	MYSQL_SYSVAR(socket), MYSQL_SYSVAR(capture_limit), MYSQL_SYSVAR(enabled), MYSQL_SYSVAR(start),
#ifdef EMBER_MYSQL
	MYSQL_SYSVAR(depth), MYSQL_SYSVAR(submitted),
#endif
	NULL,
};

#ifdef EMBER_MYSQL
static ember_show_var ember_status[] = {
	{"Ember_sent", (char *) &sent, SHOW_LONGLONG, SHOW_SCOPE_GLOBAL},
	{"Ember_dropped", (char *) &dropped, SHOW_LONGLONG, SHOW_SCOPE_GLOBAL},
	{NULL, NULL, SHOW_UNDEF, SHOW_SCOPE_UNDEF},
};
#else
static ember_show_var ember_status[] = {
	{"Ember_sent", (char *) &sent, SHOW_LONGLONG},
	{"Ember_dropped", (char *) &dropped, SHOW_LONGLONG},
	{NULL, NULL, SHOW_UNDEF},
};
#endif

/* The statement's start when one was recorded for it, else now; clears the record. */
static long long take_start(MYSQL_THD thd)
{
	long long start = (long long) THDVAR(thd, start);
	THDVAR(thd, start) = 0;
	return start ? start : now_ms();
}

/* ---- MariaDB ----------------------------------------------------------------------------------------------- */

#ifdef EMBER_MARIADB

/*
 * MariaDB's general events carry the session's user as "PRIV_USER[USER] @ HOST [IP]" and nothing else of it: the
 * account's user name is the part before the first '[', the user name the client sent the rest up to the last
 * "] @ ", and the client's address the last bracketed part.
 */
static void parse_general_user(const char *s, size_t n, event *e, char client[INET6_ADDRSTRLEN])
{
	const char *open = NULL, *at = NULL;
	client[0] = 0;
	if (!s || n < 2 || s[n - 1] != ']') {
		return;
	}
	for (size_t i = n - 1; i-- > 0;) {
		if (!open && s[i] == '[') {
			open = s + i;
		} else if (open && i + 4 <= n && !memcmp(s + i, "] @ ", 4)) {
			at = s + i;
			break;
		}
	}
	if (open) {
		canonical_ip(open + 1, (size_t) (s + n - 1 - open - 1), client);
	}
	const char *bracket = (const char *) memchr(s, '[', n);
	if (bracket && at && bracket < at) {
		e->user = bracket + 1;
		e->user_len = (size_t) (at - bracket - 1);
		if (bracket > s) {
			e->principal = true;
			e->principal_user = s;
			e->principal_user_len = (size_t) (bracket - s);
		}
	}
}

static bool is_command(const struct mysql_event_general *g, const char *name)
{
	size_t n = strlen(name);
	return g->general_command && g->general_command_length == n && !memcmp(g->general_command, name, n);
}

static void on_general(MYSQL_THD thd, const struct mysql_event_general *g)
{
	char client[INET6_ADDRSTRLEN];
	event e;
	if (g->event_subclass == MYSQL_AUDIT_GENERAL_LOG) {
		THDVAR(thd, start) = (unsigned long long) now_ms();
		return;
	}
	if (g->event_subclass != MYSQL_AUDIT_GENERAL_STATUS) {
		return;
	}
	long long ts = take_start(thd);
	bool change_user = is_command(g, "Change user");
	if (!change_user && !is_command(g, "Query") && !is_command(g, "Execute")) {
		return;
	}
	memset(&e, 0, sizeof e);
	e.connection = g->general_thread_id;
	e.error = g->general_error_code;
	parse_general_user(g->general_user, g->general_user_length, &e, client);
	e.client = client;
	if (change_user) {
		/* the connection event of a change of user describes the session before it; this one, after it */
		e.ts = now_ms();
		e.operation = "change_user";
		if (e.error) {
			e.principal = false;
		}
		e.database = g->database.str;
		e.database_len = g->database.length;
		submit_session(&e);
		return;
	}
	e.ts = ts;
	e.user = NULL;
	e.user_len = 0;
	e.query = g->general_query;
	e.query_len = g->general_query_length;
	e.target = g->database.str;
	e.target_len = g->database.length;
	submit_statement(&e);
}

static void on_connection(MYSQL_THD thd, const struct mysql_event_connection *c)
{
	char client[INET6_ADDRSTRLEN];
	event e;
	if (c->event_subclass != MYSQL_AUDIT_CONNECTION_CONNECT) {
		return;
	}
	memset(&e, 0, sizeof e);
	e.ts = now_ms();
	e.operation = "connect";
	e.connection = c->thread_id;
	e.error = c->status;
	canonical_ip(c->ip, c->ip_length, client);
	e.client = client;
	if (!c->status && c->priv_user) {
		e.principal = true;
		e.principal_user = c->priv_user;
		e.principal_user_len = c->priv_user_length;
	}
	e.user = c->user;
	e.user_len = c->user_length;
	e.database = c->database.str;
	e.database_len = c->database.length;
	submit_session(&e);
	(void) thd;
}

static void ember_notify(MYSQL_THD thd, unsigned int event_class, const void *ev)
{
	if (!ember_enabled || !thd) {
		return;
	}
	if (event_class == MYSQL_AUDIT_GENERAL_CLASS) {
		on_general(thd, (const struct mysql_event_general *) ev);
	} else if (event_class == MYSQL_AUDIT_CONNECTION_CLASS) {
		on_connection(thd, (const struct mysql_event_connection *) ev);
	}
}

static struct st_mysql_audit ember_audit = {
	MYSQL_AUDIT_INTERFACE_VERSION, NULL, ember_notify,
	{MYSQL_AUDIT_GENERAL_CLASSMASK | MYSQL_AUDIT_CONNECTION_CLASSMASK},
};

#endif

/* ---- MySQL ------------------------------------------------------------------------------------------------- */

#ifdef EMBER_MYSQL

/* Plugin services, bound by the server when it loads the plugin (it replaces the version with the service). */
struct security_context_service_st *security_context_service =
	(struct security_context_service_st *) VERSION_security_context_service;
struct plugin_registry_service_st *plugin_registry_service =
	(struct plugin_registry_service_st *) VERSION_plugin_registry_service;

static SERVICE_TYPE(registry) *registry;
static SERVICE_TYPE(mysql_thd_attributes) *thd_attributes;
static SERVICE_TYPE(mysql_string_converter) *string_converter;
static SERVICE_TYPE(mysql_string_factory) *string_factory;
static SERVICE_TYPE(mysql_connection_attributes_iterator) *connection_attributes;

static void *acquire(const char *name)
{
	my_h_service h = NULL;
	return registry && !registry->acquire(name, &h) ? (void *) h : NULL;
}

static void release(void *service)
{
	if (registry && service) {
		registry->release((my_h_service) service);
	}
}

/* The account the session authenticated as (priv_user@priv_host) and the client's address. */
static void security(MYSQL_THD thd, event *e, char client[INET6_ADDRSTRLEN], bool principal)
{
	MYSQL_SECURITY_CONTEXT ctx;
	MYSQL_LEX_CSTRING user = {NULL, 0}, host = {NULL, 0}, ip = {NULL, 0};
	client[0] = 0;
	if (thd_get_security_context(thd, &ctx)) {
		return;
	}
	if (!security_context_get_option(ctx, "ip", &ip)) {
		canonical_ip(ip.str, ip.length, client);
	}
	if (principal && !security_context_get_option(ctx, "priv_user", &user)
		&& !security_context_get_option(ctx, "priv_host", &host)) {
		e->principal = true;
		e->principal_user = user.str ? user.str : "";
		e->principal_user_len = user.length;
		e->principal_host = host.str ? host.str : "";
		e->principal_host_len = host.length;
	}
}

/* The connection attribute program_name the client sent. */
static void program(MYSQL_THD thd, event *e)
{
	my_h_connection_attributes_iterator it;
	const char *name, *value, *charset;
	size_t name_len, value_len;
	if (!connection_attributes || connection_attributes->init(thd, &it)) {
		return;
	}
	while (!connection_attributes->get(thd, &it, &name, &name_len, &value, &value_len, &charset)) {
		if (name_len == 12 && !memcmp(name, "program_name", 12)) {
			e->program = value;
			e->program_len = value_len;
			break;
		}
	}
	connection_attributes->deinit(it);
}

/* The session's default database into buf (NUL-terminated, empty when none). */
static void schema(MYSQL_THD thd, char *buf, size_t size)
{
	my_h_string s = NULL;
	buf[0] = 0;
	if (!thd_attributes || !string_converter || !string_factory || thd_attributes->get(thd, "schema", &s) || !s) {
		return;
	}
	if (string_converter->convert_to_buffer(s, buf, size, "utf8mb4")) {
		buf[0] = 0;
	}
	string_factory->destroy(s);
}

static void statement(MYSQL_THD thd, unsigned long connection, const char *text, size_t len, int error)
{
	char client[INET6_ADDRSTRLEN], db[STR_LIMIT + 1];
	event e;
	memset(&e, 0, sizeof e);
	e.ts = take_start(thd);
	e.connection = connection;
	e.error = error;
	security(thd, &e, client, true);
	e.client = client;
	program(thd, &e);
	schema(thd, db, sizeof db);
	e.query = text;
	e.query_len = len;
	e.target = db;
	e.target_len = strlen(db);
	submit_statement(&e);
}

/*
 * A top-level statement is submitted when its query event ends; the query event a prepared statement's EXECUTE runs
 * inside its own is not one.
 */
static void on_query(MYSQL_THD thd, const struct mysql_event_query *q)
{
	if (q->event_subclass == MYSQL_AUDIT_QUERY_START) {
		if (THDVAR(thd, depth)++ == 0) {
			THDVAR(thd, start) = (unsigned long long) now_ms();
		}
	} else if (q->event_subclass == MYSQL_AUDIT_QUERY_STATUS_END && THDVAR(thd, depth) && --THDVAR(thd, depth) == 0) {
		THDVAR(thd, submitted) = 1;
		statement(thd, q->connection_id, q->query.str, q->query.length, q->status);
	}
}

/*
 * The end of each statement of a COM_QUERY: one that never reached execution (a syntax error) had no query event,
 * so it is submitted from here.
 */
static void on_general(MYSQL_THD thd, const struct mysql_event_general *g)
{
	static const char query[] = "Query";
	if (g->event_subclass != MYSQL_AUDIT_GENERAL_STATUS) {
		return;
	}
	if (!THDVAR(thd, submitted) && g->general_command.length == sizeof query - 1
		&& !memcmp(g->general_command.str, query, sizeof query - 1) && g->general_query.length) {
		statement(thd, g->general_thread_id, g->general_query.str, g->general_query.length, g->general_error_code);
	}
	THDVAR(thd, submitted) = 0;
	THDVAR(thd, depth) = 0;
	THDVAR(thd, start) = 0;
}

static void on_connection(MYSQL_THD thd, const struct mysql_event_connection *c)
{
	char client[INET6_ADDRSTRLEN];
	event e;
	if (c->event_subclass != MYSQL_AUDIT_CONNECTION_CONNECT && c->event_subclass != MYSQL_AUDIT_CONNECTION_CHANGE_USER) {
		return;
	}
	memset(&e, 0, sizeof e);
	e.ts = now_ms();
	e.operation = c->event_subclass == MYSQL_AUDIT_CONNECTION_CONNECT ? "connect" : "change_user";
	e.connection = c->connection_id;
	e.error = c->status;
	security(thd, &e, client, !c->status);
	e.client = client;
	program(thd, &e);
	e.user = c->user.str;
	e.user_len = c->user.length;
	e.database = c->database.str;
	e.database_len = c->database.length;
	submit_session(&e);
}

static int ember_notify(MYSQL_THD thd, mysql_event_class_t event_class, const void *ev)
{
	if (!ember_enabled || !thd) {
		return 0;
	}
	if (event_class == MYSQL_AUDIT_QUERY_CLASS) {
		on_query(thd, (const struct mysql_event_query *) ev);
	} else if (event_class == MYSQL_AUDIT_GENERAL_CLASS) {
		on_general(thd, (const struct mysql_event_general *) ev);
	} else if (event_class == MYSQL_AUDIT_CONNECTION_CLASS) {
		on_connection(thd, (const struct mysql_event_connection *) ev);
	}
	return 0;
}

static struct st_mysql_audit ember_audit = {
	MYSQL_AUDIT_INTERFACE_VERSION, NULL, ember_notify,
	{
		(unsigned long) MYSQL_AUDIT_GENERAL_STATUS,                               /* GENERAL */
		(unsigned long) (MYSQL_AUDIT_CONNECTION_CONNECT | MYSQL_AUDIT_CONNECTION_CHANGE_USER), /* CONNECTION */
		0,                                                                        /* PARSE */
		0,                                                                        /* AUTHORIZATION */
		0,                                                                        /* TABLE_ACCESS */
		0,                                                                        /* GLOBAL_VARIABLE */
		0,                                                                        /* SERVER_STARTUP */
		0,                                                                        /* SERVER_SHUTDOWN */
		0,                                                                        /* COMMAND */
		(unsigned long) (MYSQL_AUDIT_QUERY_START | MYSQL_AUDIT_QUERY_STATUS_END), /* QUERY */
	},
};

#endif

/* ---- plugin ------------------------------------------------------------------------------------------------ */

static int ember_init(void *p)
{
	size_t n = ember_socket ? strlen(ember_socket) : 0;
	(void) p;
	memset(&addr, 0, sizeof addr);
	addr.sun_family = AF_UNIX;
	standalone = (ember_key_file && *ember_key_file) || (ember_node && *ember_node) ||
		(ember_addresses && *ember_addresses) || (ember_api_url && *ember_api_url);
	if (standalone) {
		/* Plugin init runs in the server process, before any audit callback. The sender owns fd. */
		if (ember_enabled && ember_load(&native)) {
			sender = native.start(ember_key_file, "database_cluster", ember_node, ember_addresses, ember_api_url);
			fd = native.fd(sender);
		}
		if (ember_enabled && fd < 0) {
			fprintf(stderr, "ember: standalone sender unavailable: every submission is dropped\n");
		}
	} else if (!n || n >= sizeof addr.sun_path) {
		addr_len = 0;
		fprintf(stderr, "ember: invalid ember_socket \"%s\": every submission is dropped\n", n ? ember_socket : "");
	} else {
		memcpy(addr.sun_path, ember_socket, n);
		addr_len = (socklen_t) (offsetof(struct sockaddr_un, sun_path) + n + 1);
		fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
		if (fd < 0) {
			fprintf(stderr, "ember: no socket: %s: every submission is dropped\n", strerror(errno));
		}
	}
#ifdef EMBER_MYSQL
	registry = mysql_plugin_registry_acquire();
	thd_attributes = (SERVICE_TYPE(mysql_thd_attributes) *) acquire("mysql_thd_attributes");
	string_converter = (SERVICE_TYPE(mysql_string_converter) *) acquire("mysql_string_converter");
	string_factory = (SERVICE_TYPE(mysql_string_factory) *) acquire("mysql_string_factory");
	connection_attributes =
		(SERVICE_TYPE(mysql_connection_attributes_iterator) *) acquire("mysql_connection_attributes_iterator");
#endif
	return 0;
}

static int ember_deinit(void *p)
{
	(void) p;
#ifdef EMBER_MYSQL
	release((void *) thd_attributes);
	release((void *) string_converter);
	release((void *) string_factory);
	release((void *) connection_attributes);
	thd_attributes = NULL;
	string_converter = NULL;
	string_factory = NULL;
	connection_attributes = NULL;
	if (registry) {
		mysql_plugin_registry_release(registry);
		registry = NULL;
	}
#endif
	if (native.lib) {
		native.stop(sender);
		sender = NULL;
		dlclose(native.lib);
		native.lib = NULL;
	} else if (fd >= 0) {
		close(fd);
	}
	fd = -1;
	return 0;
}

#ifdef EMBER_MARIADB
maria_declare_plugin(ember)
{
	MYSQL_AUDIT_PLUGIN, &ember_audit, "ember", "Cloudproud", "Ember database sensor", PLUGIN_LICENSE_GPL,
	ember_init, ember_deinit, 0x0100, ember_status, ember_vars, "1.0", MariaDB_PLUGIN_MATURITY_STABLE,
}
maria_declare_plugin_end;
#else
mysql_declare_plugin(ember)
{
	MYSQL_AUDIT_PLUGIN, &ember_audit, "ember", "Cloudproud", "Ember database sensor", PLUGIN_LICENSE_GPL,
	ember_init, NULL, ember_deinit, 0x0100, ember_status, ember_vars, NULL, 0,
}
mysql_declare_plugin_end;
#endif
