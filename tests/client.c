/*
 * The SQL client tests/runner.py drives (one process per session), built against MariaDB Connector/C.
 * It reads commands from stdin, one per line, fields separated by tabs, with `\\`, `\t` and `\n`
 * escaped, and answers each with one line: `ok [ID]` or `error ERRNO MESSAGE`. In the commands below, ID is that
 * answer's value.
 *
 *   connect HOST PORT SOCKET USER PASSWORD DATABASE PROGRAM MULTI
 *                                                                ID: the connection id; MULTI 1 allows several
 *                                                                statements in one `sql`
 *   sql TEXT                                                     runs it and reads every result
 *   prepare TEXT PARAM...                                        prepares, executes with string parameters, closes
 *   bulk TEXT INT...                                             prepares, executes once with an array of integers for
 *                                                                its only parameter, closes
 *   change_user USER PASSWORD DATABASE                           ID: the connection id
 *   value TEXT                                                   ID: the first row's last column
 *
 * Empty fields are NULL (no database, no program, the default socket). The client sends nothing of its own besides
 * the commands: no statements at connect, no reconnects.
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <mysql.h>

#define MAX_FIELDS 16

static MYSQL *db;

static char *nul_if_empty(char *s)
{
	return s && *s ? s : NULL;
}

/* Splits a line into tab-separated fields in place, undoing the escapes; returns the number of fields. */
static int split(char *line, char **fields)
{
	int n = 0;
	char *out = line;
	fields[n++] = out;
	for (char *p = line; *p && *p != '\n'; p++) {
		if (*p == '\t') {
			*out++ = 0;
			if (n == MAX_FIELDS) {
				break;
			}
			fields[n++] = out;
		} else if (*p == '\\' && p[1]) {
			p++;
			*out++ = *p == 't' ? '\t' : *p == 'n' ? '\n' : *p;
		} else {
			*out++ = *p;
		}
	}
	*out = 0;
	return n;
}

static void answer_error(unsigned int no, const char *msg)
{
	printf("error %u %s\n", no, msg);
}

static void do_connect(char **f, int n)
{
	if (n < 9) {
		answer_error(0, "connect needs 8 fields");
		return;
	}
	if (db) {
		mysql_close(db);
	}
	db = mysql_init(NULL);
	unsigned int timeout = 10;
	mysql_optionsv(db, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
	if (nul_if_empty(f[7])) {
		mysql_optionsv(db, MYSQL_OPT_CONNECT_ATTR_ADD, "program_name", f[7]);
	}
	if (!mysql_real_connect(db, nul_if_empty(f[1]), f[4], f[5], nul_if_empty(f[6]), (unsigned int) atoi(f[2]),
			nul_if_empty(f[3]), !strcmp(f[8], "1") ? CLIENT_MULTI_STATEMENTS : 0)) {
		answer_error(mysql_errno(db), mysql_error(db));
		mysql_close(db);
		db = NULL;
		return;
	}
	printf("ok %lu\n", mysql_thread_id(db));
}

static void do_sql(char **f, int n)
{
	if (n < 2 || !db) {
		answer_error(0, "sql needs a connection and a statement");
		return;
	}
	if (mysql_real_query(db, f[1], strlen(f[1]))) {
		answer_error(mysql_errno(db), mysql_error(db));
		return;
	}
	do {
		MYSQL_RES *res = mysql_store_result(db);
		if (res) {
			mysql_free_result(res);
		} else if (mysql_errno(db)) {
			answer_error(mysql_errno(db), mysql_error(db));
			return;
		}
	} while (!mysql_next_result(db));
	if (mysql_errno(db)) {
		answer_error(mysql_errno(db), mysql_error(db));
		return;
	}
	printf("ok\n");
}

static void do_prepare(char **f, int n)
{
	MYSQL_BIND bind[MAX_FIELDS];
	unsigned long lengths[MAX_FIELDS];
	if (n < 2 || !db) {
		answer_error(0, "prepare needs a connection and a statement");
		return;
	}
	MYSQL_STMT *stmt = mysql_stmt_init(db);
	if (mysql_stmt_prepare(stmt, f[1], strlen(f[1]))) {
		answer_error(mysql_stmt_errno(stmt), mysql_stmt_error(stmt));
		mysql_stmt_close(stmt);
		return;
	}
	memset(bind, 0, sizeof bind);
	for (int i = 2; i < n; i++) {
		lengths[i - 2] = strlen(f[i]);
		bind[i - 2].buffer_type = MYSQL_TYPE_STRING;
		bind[i - 2].buffer = f[i];
		bind[i - 2].buffer_length = lengths[i - 2];
		bind[i - 2].length = &lengths[i - 2];
	}
	if ((n > 2 && mysql_stmt_bind_param(stmt, bind)) || mysql_stmt_execute(stmt) || mysql_stmt_store_result(stmt)) {
		answer_error(mysql_stmt_errno(stmt), mysql_stmt_error(stmt));
		mysql_stmt_close(stmt);
		return;
	}
	mysql_stmt_free_result(stmt);
	mysql_stmt_close(stmt);
	printf("ok\n");
}

static void do_bulk(char **f, int n)
{
	MYSQL_BIND bind;
	int values[MAX_FIELDS];
	unsigned int rows = (unsigned int) (n - 2);
	if (n < 3 || !db) {
		answer_error(0, "bulk needs a connection, a statement and values");
		return;
	}
	MYSQL_STMT *stmt = mysql_stmt_init(db);
	memset(&bind, 0, sizeof bind);
	for (int i = 2; i < n; i++) {
		values[i - 2] = atoi(f[i]);
	}
	bind.buffer_type = MYSQL_TYPE_LONG;
	bind.buffer = values;
	if (mysql_stmt_prepare(stmt, f[1], strlen(f[1])) || mysql_stmt_attr_set(stmt, STMT_ATTR_ARRAY_SIZE, &rows) ||
			mysql_stmt_bind_param(stmt, &bind) || mysql_stmt_execute(stmt)) {
		answer_error(mysql_stmt_errno(stmt), mysql_stmt_error(stmt));
	} else {
		printf("ok\n");
	}
	mysql_stmt_close(stmt);
}

static void do_value(char **f, int n)
{
	if (n < 2 || !db) {
		answer_error(0, "value needs a connection and a statement");
		return;
	}
	if (mysql_real_query(db, f[1], strlen(f[1]))) {
		answer_error(mysql_errno(db), mysql_error(db));
		return;
	}
	MYSQL_RES *res = mysql_store_result(db);
	MYSQL_ROW row = res ? mysql_fetch_row(res) : NULL;
	if (!row) {
		answer_error(mysql_errno(db), "no row");
	} else {
		unsigned int last = mysql_num_fields(res) - 1;
		printf("ok %s\n", row[last] ? row[last] : "NULL");
	}
	if (res) {
		mysql_free_result(res);
	}
}

static void do_change_user(char **f, int n)
{
	if (n < 4 || !db) {
		answer_error(0, "change_user needs a connection and 3 fields");
		return;
	}
	if (mysql_change_user(db, f[1], f[2], nul_if_empty(f[3]))) {
		answer_error(mysql_errno(db), mysql_error(db));
		return;
	}
	printf("ok %lu\n", mysql_thread_id(db));
}

int main(void)
{
	size_t cap = 0;
	char *line = NULL;
	char *f[MAX_FIELDS];
	setvbuf(stdout, NULL, _IOLBF, 0);
	while (getline(&line, &cap, stdin) > 0) {
		int n = split(line, f);
		if (!strcmp(f[0], "connect")) {
			do_connect(f, n);
		} else if (!strcmp(f[0], "sql")) {
			do_sql(f, n);
		} else if (!strcmp(f[0], "prepare")) {
			do_prepare(f, n);
		} else if (!strcmp(f[0], "bulk")) {
			do_bulk(f, n);
		} else if (!strcmp(f[0], "value")) {
			do_value(f, n);
		} else if (!strcmp(f[0], "change_user")) {
			do_change_user(f, n);
		} else {
			answer_error(0, "unknown command");
		}
	}
	if (db) {
		mysql_close(db);
	}
	free(line);
	return 0;
}
