/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * SPDX-License-Identifier: ISC
 *
 * examples/06_sqlxtc/quack.c
 *	Hand-rolled JSON parser/encoder for the Quack wire protocol.
 *	~400 LOC, no external deps.  Handles only the fixed set of
 *	objects the protocol uses; unknown shapes are rejected.
 */

#include "quack.h"

#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================ */
/*  buffer                                                       */
/* ============================================================ */

int
quack_buf_init(quack_buf_t *b, size_t initial_cap)
{
	if (initial_cap < 64) initial_cap = 64;
	b->p = (char *)malloc(initial_cap);
	if (!b->p) return -1;
	b->len = 0;
	b->cap = b->base = initial_cap;
	b->charge = NULL;
	b->charge_arg = NULL;
	return 0;
}

void
quack_buf_free(quack_buf_t *b)
{
	if (!b) return;
	if (b->charge != NULL && b->cap > b->base)
		(void)b->charge(b->charge_arg, -(int64_t)(b->cap - b->base));
	free(b->p);
	b->p = NULL;
	b->len = b->cap = 0;
}

void
quack_buf_trim(quack_buf_t *b)
{
	char *np;
	b->len = 0;
	if (b->cap <= b->base || (np = (char *)realloc(b->p, b->base)) == NULL)
		return;
	if (b->charge != NULL)
		(void)b->charge(b->charge_arg, -(int64_t)(b->cap - b->base));
	b->p = np;
	b->cap = b->base;
}

void
quack_buf_reset(quack_buf_t *b)
{
	b->len = 0;
}

static int
buf_grow(quack_buf_t *b, size_t need)
{
	size_t newcap;
	char  *np;
	if (b->len + need <= b->cap)
		return 0;
	newcap = b->cap ? b->cap : 64;
	while (newcap < b->len + need) newcap *= 2;
	if (b->charge != NULL &&
	    b->charge(b->charge_arg, (int64_t)(newcap - b->cap)) != 0)
		return -1;
	np = (char *)realloc(b->p, newcap);
	if (!np) {
		if (b->charge != NULL)
			(void)b->charge(b->charge_arg, -(int64_t)(newcap - b->cap));
		return -1;
	}
	b->p = np;
	b->cap = newcap;
	return 0;
}

int
quack_append_raw(quack_buf_t *b, const char *s, size_t n)
{
	if (buf_grow(b, n) < 0) return -1;
	memcpy(b->p + b->len, s, n);
	b->len += n;
	return 0;
}

static int
buf_putc(quack_buf_t *b, char c)
{
	if (buf_grow(b, 1) < 0) return -1;
	b->p[b->len++] = c;
	return 0;
}

static int
buf_putcstr(quack_buf_t *b, const char *s)
{
	return quack_append_raw(b, s, strlen(s));
}

/* ============================================================ */
/*  JSON string append                                           */
/* ============================================================ */

int
quack_append_jstring(quack_buf_t *b, const char *s, size_t n)
{
	size_t i;
	if (buf_putc(b, '"') < 0) return -1;
	for (i = 0; i < n; i++) {
		unsigned char c = (unsigned char)s[i];
		char esc[8];
		switch (c) {
		case '"':  if (quack_append_raw(b, "\\\"", 2) < 0) return -1; break;
		case '\\': if (quack_append_raw(b, "\\\\", 2) < 0) return -1; break;
		case '\b': if (quack_append_raw(b, "\\b",  2) < 0) return -1; break;
		case '\f': if (quack_append_raw(b, "\\f",  2) < 0) return -1; break;
		case '\n': if (quack_append_raw(b, "\\n",  2) < 0) return -1; break;
		case '\r': if (quack_append_raw(b, "\\r",  2) < 0) return -1; break;
		case '\t': if (quack_append_raw(b, "\\t",  2) < 0) return -1; break;
		default:
			if (c < 0x20) {
				int k = snprintf(esc, sizeof esc, "\\u%04x", c);
				if (quack_append_raw(b, esc, (size_t)k) < 0)
					return -1;
			} else {
				if (buf_putc(b, (char)c) < 0) return -1;
			}
		}
	}
	if (buf_putc(b, '"') < 0) return -1;
	return 0;
}

/* ============================================================ */
/*  emit                                                         */
/* ============================================================ */

int
quack_emit_hello(quack_buf_t *b, const char *version)
{
	int rc = 0;
	rc |= buf_putcstr(b, "{\"hello\":\"sqlxtc\",\"version\":\"");
	rc |= buf_putcstr(b, version);
	rc |= buf_putcstr(b, "\",\"quack\":1}\n");
	return rc < 0 ? -1 : 0;
}

int
quack_emit_pong(quack_buf_t *b)
{
	return buf_putcstr(b, "{\"pong\":1}\n");
}

int
quack_emit_err(quack_buf_t *b, const char *msg)
{
	int rc = 0;
	rc |= buf_putcstr(b, "{\"err\":");
	rc |= quack_append_jstring(b, msg, strlen(msg));
	rc |= buf_putcstr(b, "}\n");
	return rc < 0 ? -1 : 0;
}

int
quack_emit_cols_begin(quack_buf_t *b)
{
	return buf_putcstr(b, "{\"cols\":[");
}

int
quack_emit_cols_name(quack_buf_t *b, int i, const char *name)
{
	int rc = 0;
	if (i > 0) rc |= buf_putc(b, ',');
	rc |= quack_append_jstring(b, name ? name : "",
	                           name ? strlen(name) : 0);
	return rc < 0 ? -1 : 0;
}

int
quack_emit_cols_end(quack_buf_t *b)
{
	return buf_putcstr(b, "]}\n");
}

int
quack_emit_row_begin(quack_buf_t *b)
{
	return buf_putcstr(b, "{\"row\":[");
}

int
quack_emit_row_int(quack_buf_t *b, int i, int64_t v)
{
	char tmp[32];
	int  rc = 0;
	int  k = snprintf(tmp, sizeof tmp, "%lld", (long long)v);
	if (i > 0) rc |= buf_putc(b, ',');
	rc |= quack_append_raw(b, tmp, (size_t)k);
	return rc < 0 ? -1 : 0;
}

int
quack_emit_row_double(quack_buf_t *b, int i, double v)
{
	char tmp[64];
	int  rc = 0;
	int  k;
	if (i > 0) rc |= buf_putc(b, ',');
	if (v != v) {
		rc |= buf_putcstr(b, "null");    /* NaN: SQLite has none (NULL) */
	} else if (v == 1.0/0.0 || v == -1.0/0.0) {
		/* +-Inf: an out-of-range JSON number, which JSON parsers read
		 * as +-infinity (SQLite stores e.g. 1e400 as REAL Inf). */
		rc |= buf_putcstr(b, v > 0 ? "1e999" : "-1e999");
	} else {
		k = snprintf(tmp, sizeof tmp, "%.17g", v);
		/* %.17g strips trailing zeros, turning 4.0 into 4.
		 * Preserve float type information for JSON consumers
		 * by appending ".0" when the rendering has no decimal
		 * point or exponent. */
		if (k > 0 && k < (int)sizeof tmp) {
			int has_dot_or_exp = 0;
			int j;
			for (j = 0; j < k; j++) {
				char c = tmp[j];
				if (c == '.' || c == 'e' || c == 'E' ||
				    c == 'n' || c == 'i') {
					has_dot_or_exp = 1;
					break;
				}
			}
			if (!has_dot_or_exp && k + 2 < (int)sizeof tmp) {
				tmp[k++] = '.';
				tmp[k++] = '0';
				tmp[k]   = '\0';
			}
		}
		rc |= quack_append_raw(b, tmp, (size_t)k);
	}
	return rc < 0 ? -1 : 0;
}

int
quack_emit_row_text(quack_buf_t *b, int i, const char *s, size_t n)
{
	int rc = 0;
	if (i > 0) rc |= buf_putc(b, ',');
	rc |= quack_append_jstring(b, s, n);
	return rc < 0 ? -1 : 0;
}

int
quack_emit_row_null(quack_buf_t *b, int i)
{
	int rc = 0;
	if (i > 0) rc |= buf_putc(b, ',');
	rc |= buf_putcstr(b, "null");
	return rc < 0 ? -1 : 0;
}

static const char base64_alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

int
quack_emit_row_blob(quack_buf_t *b, int i, const void *p, size_t n)
{
	const unsigned char *bytes = (const unsigned char *)p;
	size_t out_len = 4 * ((n + 2) / 3);
	size_t j;
	int    rc = 0;
	if (i > 0) rc |= buf_putc(b, ',');
	rc |= buf_putc(b, '"');
	if (buf_grow(b, out_len) < 0) return -1;
	for (j = 0; j + 3 <= n; j += 3) {
		uint32_t w = ((uint32_t)bytes[j] << 16) |
		             ((uint32_t)bytes[j+1] << 8) |
		              (uint32_t)bytes[j+2];
		b->p[b->len++] = base64_alphabet[(w >> 18) & 0x3f];
		b->p[b->len++] = base64_alphabet[(w >> 12) & 0x3f];
		b->p[b->len++] = base64_alphabet[(w >>  6) & 0x3f];
		b->p[b->len++] = base64_alphabet[ w        & 0x3f];
	}
	if (j < n) {
		uint32_t w = (uint32_t)bytes[j] << 16;
		if (j + 1 < n) w |= (uint32_t)bytes[j+1] << 8;
		b->p[b->len++] = base64_alphabet[(w >> 18) & 0x3f];
		b->p[b->len++] = base64_alphabet[(w >> 12) & 0x3f];
		b->p[b->len++] = (j + 1 < n) ?
		    base64_alphabet[(w >> 6) & 0x3f] : '=';
		b->p[b->len++] = '=';
	}
	rc |= buf_putc(b, '"');
	return rc < 0 ? -1 : 0;
}

int
quack_emit_row_end(quack_buf_t *b)
{
	return buf_putcstr(b, "]}\n");
}

int
quack_emit_done(quack_buf_t *b, int64_t n_rows)
{
	char tmp[64];
	int  k = snprintf(tmp, sizeof tmp,
	                  "{\"done\":%lld}\n", (long long)n_rows);
	return quack_append_raw(b, tmp, (size_t)k);
}

/* ============================================================ */
/*  decoder -- a tiny one-pass scanner                           */
/* ============================================================ */

typedef struct {
	const char *p;
	size_t      len;
	size_t      pos;
	const char *err;
} jp_t;

static void
jp_skip(jp_t *j)
{
	while (j->pos < j->len) {
		char c = j->p[j->pos];
		if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
			j->pos++;
		else break;
	}
}

static int
jp_peek(jp_t *j, char *out)
{
	jp_skip(j);
	if (j->pos >= j->len) return -1;
	*out = j->p[j->pos];
	return 0;
}

static int
jp_eat(jp_t *j, char c)
{
	jp_skip(j);
	if (j->pos < j->len && j->p[j->pos] == c) { j->pos++; return 0; }
	j->err = "expected punctuation";
	return -1;
}

/* Parse a JSON string from j into [out_p, out_len) (pointer into the
 * source buffer; we don't unescape -- the protocol fields we care
 * about are SQL strings where escapes are rare).  We handle escapes
 * by recording the un-escaped span via an out-buffer if requested,
 * but for this server we only consume, validate, and remember the
 * span and unescape lazily in the caller.  Here: parse and return
 * the [start,end) span between the quotes, EXCLUDING the quotes.
 *
 * Note: this does NOT unescape.  For the SQL field we want the raw
 * un-escaped contents; if the client embedded \n in JSON we have to
 * undo that.  We unescape into the same buffer in-place when needed
 * via a separate pass: see jp_string_unesc below. */
static int
jp_string_span(jp_t *j, const char **out_p, size_t *out_len)
{
	if (jp_eat(j, '"') < 0) return -1;
	*out_p = j->p + j->pos;
	while (j->pos < j->len) {
		char c = j->p[j->pos];
		if (c == '"') {
			*out_len = (size_t)((j->p + j->pos) - *out_p);
			j->pos++;
			return 0;
		}
		if (c == '\\') {
			if (j->pos + 1 >= j->len) break;
			j->pos += 2;
			continue;
		}
		j->pos++;
	}
	j->err = "unterminated string";
	return -1;
}

/* Unescape a JSON string span IN PLACE (the decoded text is never
 * longer than its escaped form, so it fits where it was); sets *n to the
 * decoded length.  \uXXXX is the code point in UTF-8 (shortcut: no
 * surrogate pairs, as jp_string_dup_unesc; upgrade both together).
 * Returns 0, or -1 on a malformed escape. */
static int
jp_unesc_inplace(char *p, size_t *n)
{
	size_t i, o = 0;
	for (i = 0; i < *n; i++) {
		unsigned v = 0;
		int k;
		if (p[i] != '\\') { p[o++] = p[i]; continue; }
		if (++i >= *n) return -1;
		switch (p[i]) {
		case '"': case '\\': case '/': p[o++] = p[i]; break;
		case 'b': p[o++] = '\b'; break;
		case 'f': p[o++] = '\f'; break;
		case 'n': p[o++] = '\n'; break;
		case 'r': p[o++] = '\r'; break;
		case 't': p[o++] = '\t'; break;
		case 'u':
			if (i + 4 >= *n) return -1;
			for (k = 0; k < 4; k++) {
				char c = p[++i];
				v <<= 4;
				if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
				else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
				else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
				else return -1;
			}
			if (v < 0x80) {
				p[o++] = (char)v;
			} else if (v < 0x800) {
				p[o++] = (char)(0xC0 | (v >> 6));
				p[o++] = (char)(0x80 | (v & 0x3F));
			} else {
				p[o++] = (char)(0xE0 | (v >> 12));
				p[o++] = (char)(0x80 | ((v >> 6) & 0x3F));
				p[o++] = (char)(0x80 | (v & 0x3F));
			}
			break;
		default:
			return -1;
		}
	}
	*n = o;
	return 0;
}

/* Unescape a JSON string span (which we may have copied verbatim)
 * into a freshly allocated NUL-terminated buffer.  Returns malloc'd
 * memory on success; NULL on alloc failure or invalid escape. */
static char *
jp_string_dup_unesc(const char *p, size_t n, size_t *out_len)
{
	char  *out;
	size_t i, j = 0;
	out = (char *)malloc(n + 1);
	if (!out) return NULL;
	for (i = 0; i < n; i++) {
		if (p[i] != '\\') { out[j++] = p[i]; continue; }
		if (i + 1 >= n) { free(out); return NULL; }
		switch (p[++i]) {
		case '"':  out[j++] = '"';  break;
		case '\\': out[j++] = '\\'; break;
		case '/':  out[j++] = '/';  break;
		case 'b':  out[j++] = '\b'; break;
		case 'f':  out[j++] = '\f'; break;
		case 'n':  out[j++] = '\n'; break;
		case 'r':  out[j++] = '\r'; break;
		case 't':  out[j++] = '\t'; break;
		case 'u': {
			unsigned v = 0;
			int k;
			if (i + 4 >= n) { free(out); return NULL; }
			for (k = 0; k < 4; k++) {
				char c = p[++i];
				v <<= 4;
				if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
				else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
				else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
				else { free(out); return NULL; }
			}
			/* Encode as UTF-8.  We don't handle surrogate pairs;
			 * good enough for the SQL we expect. */
			if (v < 0x80) {
				out[j++] = (char)v;
			} else if (v < 0x800) {
				out[j++] = (char)(0xC0 | (v >> 6));
				out[j++] = (char)(0x80 | (v & 0x3F));
			} else {
				out[j++] = (char)(0xE0 | (v >> 12));
				out[j++] = (char)(0x80 | ((v >> 6) & 0x3F));
				out[j++] = (char)(0x80 | (v & 0x3F));
			}
			break;
		}
		default:
			free(out);
			return NULL;
		}
	}
	out[j] = '\0';
	if (out_len) *out_len = j;
	return out;
}

static int
jp_int(jp_t *j, int64_t *out)
{
	int64_t v = 0;
	int     neg = 0;
	int     have = 0;
	jp_skip(j);
	if (j->pos < j->len && j->p[j->pos] == '-') { neg = 1; j->pos++; }
	while (j->pos < j->len) {
		char c = j->p[j->pos];
		if (c < '0' || c > '9') break;
		/* Reject, do not wrap: v * 10 + d past INT64_MAX is signed
		 * overflow (UB), and in practice turned a 23-digit "limit"
		 * into an arbitrary positive value. */
		if (v > (INT64_MAX - (c - '0')) / 10) {
			j->err = "integer out of range";
			return -1;
		}
		v = v * 10 + (c - '0');
		j->pos++;
		have = 1;
	}
	if (!have) { j->err = "expected integer"; return -1; }
	*out = neg ? -v : v;
	return 0;
}

/*
 * Parse a JSON number, distinguishing integer from floating point.
 * A token containing '.', 'e', or 'E' is a double; otherwise an int.
 * Copies the token into a small NUL-terminated buffer so strtod/strtoll
 * cannot read past the (not necessarily NUL-terminated) line span.
 */
static int
jp_number(jp_t *j, int *is_dbl, int64_t *iv, double *dv)
{
	size_t start, tn;
	int    is_float = 0;
	char   tmp[64];
	jp_skip(j);
	start = j->pos;
	if (j->pos < j->len && (j->p[j->pos] == '-' || j->p[j->pos] == '+'))
		j->pos++;
	while (j->pos < j->len) {
		char c = j->p[j->pos];
		if (c >= '0' && c <= '9') { j->pos++; continue; }
		if (c == '.' || c == 'e' || c == 'E' ||
		    c == '+' || c == '-') { is_float = 1; j->pos++; continue; }
		break;
	}
	if (j->pos == start) { j->err = "expected number"; return -1; }
	tn = j->pos - start;
	if (tn >= sizeof tmp) tn = sizeof tmp - 1;
	memcpy(tmp, j->p + start, tn);
	tmp[tn] = '\0';
	if (is_float) { *dv = strtod(tmp, NULL); *is_dbl = 1; return 0; }
	/* strtoll saturates to LLONG_MIN/MAX on overflow and says so only
	 * through errno: an out-of-range integer is an error, not a clamp. */
	errno = 0;
	*iv = strtoll(tmp, NULL, 10);
	*is_dbl = 0;
	if (errno == ERANGE) { j->err = "integer out of range"; return -1; }
	return 0;
}

/* The deepest nesting a skipped value may have: jp_skip_value() calls
 * itself once per level, on a fiber's stack, and the client chooses the
 * nesting. */
#define JP_MAX_DEPTH 64

/* Skip a JSON value (any type) without keeping it.  depth is the number
 * of arrays and objects already open around it. */
static int jp_skip_value(jp_t *j, int depth);

static int
jp_skip_string(jp_t *j)
{
	const char *p; size_t n;
	return jp_string_span(j, &p, &n);
}

static int
jp_skip_value(jp_t *j, int depth)
{
	char c;
	if (jp_peek(j, &c) < 0) { j->err = "unexpected eof"; return -1; }
	if (c == '"') return jp_skip_string(j);
	if ((c == '{' || c == '[') && depth >= JP_MAX_DEPTH) {
		j->err = "json: nested too deeply";
		return -1;
	}
	if (c == '{') {
		j->pos++;
		jp_skip(j);
		if (jp_peek(j, &c) == 0 && c == '}') { j->pos++; return 0; }
		for (;;) {
			if (jp_skip_string(j) < 0) return -1;
			if (jp_eat(j, ':') < 0) return -1;
			if (jp_skip_value(j, depth + 1) < 0) return -1;
			jp_skip(j);
			if (j->pos < j->len && j->p[j->pos] == ',') {
				j->pos++; continue;
			}
			break;
		}
		return jp_eat(j, '}');
	}
	if (c == '[') {
		j->pos++;
		jp_skip(j);
		if (jp_peek(j, &c) == 0 && c == ']') { j->pos++; return 0; }
		for (;;) {
			if (jp_skip_value(j, depth + 1) < 0) return -1;
			jp_skip(j);
			if (j->pos < j->len && j->p[j->pos] == ',') {
				j->pos++; continue;
			}
			break;
		}
		return jp_eat(j, ']');
	}
	if (c == '-' || (c >= '0' && c <= '9')) {
		while (j->pos < j->len) {
			char k = j->p[j->pos];
			if ((k >= '0' && k <= '9') || k == '-' || k == '+' ||
			    k == '.' || k == 'e' || k == 'E') {
				j->pos++;
			} else break;
		}
		return 0;
	}
	if (c == 't' && j->pos + 4 <= j->len &&
	    memcmp(j->p + j->pos, "true", 4) == 0) {
		j->pos += 4; return 0;
	}
	if (c == 'f' && j->pos + 5 <= j->len &&
	    memcmp(j->p + j->pos, "false", 5) == 0) {
		j->pos += 5; return 0;
	}
	if (c == 'n' && j->pos + 4 <= j->len &&
	    memcmp(j->p + j->pos, "null", 4) == 0) {
		j->pos += 4; return 0;
	}
	j->err = "unrecognized value";
	return -1;
}

int
quack_parse(char *line, size_t len, quack_msg_t *msg)
{
	jp_t j;
	char c;
	int  saw_q = 0, saw_ping = 0, saw_quit = 0;
	const char *q_span_p = NULL;
	size_t q_span_n = 0;
	int64_t limit = 0;
	int     q_has_escape = 0;

	memset(msg, 0, sizeof *msg);
	msg->kind = QUACK_MSG_NONE;

	j.p = line; j.len = len; j.pos = 0; j.err = NULL;

	if (jp_eat(&j, '{') < 0) {
		msg->err = "json: expected object";
		return -1;
	}
	jp_skip(&j);
	if (jp_peek(&j, &c) == 0 && c == '}') { j.pos++; goto done; }

	for (;;) {
		const char *kp; size_t kn;
		if (jp_string_span(&j, &kp, &kn) < 0) {
			msg->err = j.err ? j.err : "json: bad key";
			return -1;
		}
		if (jp_eat(&j, ':') < 0) {
			msg->err = "json: expected ':'";
			return -1;
		}
		jp_skip(&j);

		if (kn == 1 && kp[0] == 'q') {
			const char *vp; size_t vn; size_t i;
			if (jp_string_span(&j, &vp, &vn) < 0) {
				msg->err = "json: 'q' must be a string";
				return -1;
			}
			q_span_p = vp;
			q_span_n = vn;
			for (i = 0; i < vn; i++) {
				if (vp[i] == '\\') { q_has_escape = 1; break; }
			}
			saw_q = 1;
		} else if (kn == 5 && memcmp(kp, "limit", 5) == 0) {
			if (jp_int(&j, &limit) < 0) {
				msg->err = "json: 'limit' must be int";
				return -1;
			}
		} else if (kn == 6 && memcmp(kp, "params", 6) == 0) {
			/* params: [ value, ... ] -- int / text / null. */
			char pc;
			if (jp_eat(&j, '[') < 0) {
				msg->err = "json: 'params' must be array";
				return -1;
			}
			jp_skip(&j);
			if (jp_peek(&j, &pc) == 0 && pc == ']') {
				j.pos++;        /* empty array */
			} else for (;;) {
				struct quack_param *prm;
				if (msg->n_params >= QUACK_MAX_PARAMS) {
					msg->err = "json: too many params";
					return -1;
				}
				prm = &msg->params[msg->n_params];
				jp_skip(&j);
				if (jp_peek(&j, &pc) < 0) {
					msg->err = "json: bad params"; return -1;
				}
				if (pc == '"') {
					const char *sp; size_t sn, i2;
					if (jp_string_span(&j, &sp, &sn) < 0) {
						msg->err = "json: bad param string";
						return -1;
					}
					for (i2 = 0; i2 < sn; i2++)
						if (sp[i2] == '\\') break;
					/* An escaped value is decoded in place (the
					 * caller's line buffer is writable and lives
					 * until the query has run). */
					if (i2 < sn && jp_unesc_inplace((char *)(uintptr_t)sp,
					    &sn) != 0) {
						msg->err = "json: bad escape in param";
						return -1;
					}
					prm->type = QUACK_P_TEXT;
					prm->sval = sp;
					prm->slen = sn;
				} else if (pc == 'n') {
					if (jp_skip_value(&j, 0) < 0) {
						msg->err = "json: bad param"; return -1;
					}
					prm->type = QUACK_P_NULL;
				} else if (pc == '-' || (pc >= '0' && pc <= '9')) {
					int isd = 0;
					if (jp_number(&j, &isd, &prm->ival,
					    &prm->dval) < 0) {
						msg->err = "json: bad param number";
						return -1;
					}
					prm->type = isd ? QUACK_P_FLOAT
					                : QUACK_P_INT;
				} else if (pc == '{') {
					/* Blob param: {"hex":".."} or {"b64":".."}. */
					const char *kp2; size_t kn2;
					const char *vp; size_t vn;
					if (jp_eat(&j, '{') < 0 ||
					    jp_string_span(&j, &kp2, &kn2) < 0 ||
					    jp_eat(&j, ':') < 0) {
						msg->err = "json: bad blob param";
						return -1;
					}
					if (kn2 == 3 && memcmp(kp2, "hex", 3) == 0)
						prm->blob_b64 = 0;
					else if (kn2 == 3 && memcmp(kp2, "b64", 3) == 0)
						prm->blob_b64 = 1;
					else {
						msg->err = "json: blob key must be hex|b64";
						return -1;
					}
					if (jp_string_span(&j, &vp, &vn) < 0 ||
					    jp_eat(&j, '}') < 0) {
						msg->err = "json: bad blob value";
						return -1;
					}
					prm->type = QUACK_P_BLOB;
					prm->sval = vp;
					prm->slen = vn;
				} else {
					msg->err = "json: unsupported param type";
					return -1;
				}
				msg->n_params++;
				jp_skip(&j);
				if (j.pos < j.len && j.p[j.pos] == ',') {
					j.pos++; continue;
				}
				if (jp_eat(&j, ']') < 0) {
					msg->err = "json: expected ']'";
					return -1;
				}
				break;
			}
		} else if (kn == 4 && memcmp(kp, "ping", 4) == 0) {
			int64_t v;
			if (jp_int(&j, &v) < 0) {
				msg->err = "json: 'ping' must be int";
				return -1;
			}
			saw_ping = 1;
		} else if (kn == 4 && memcmp(kp, "quit", 4) == 0) {
			int64_t v;
			if (jp_int(&j, &v) < 0) {
				msg->err = "json: 'quit' must be int";
				return -1;
			}
			saw_quit = 1;
		} else {
			if (jp_skip_value(&j, 0) < 0) {
				msg->err = j.err ? j.err :
				    "json: unrecognized value";
				return -1;
			}
		}

		jp_skip(&j);
		if (j.pos < j.len && j.p[j.pos] == ',') {
			j.pos++; continue;
		}
		break;
	}
	if (jp_eat(&j, '}') < 0) {
		msg->err = "json: expected '}'";
		return -1;
	}

done:
	if (saw_q) {
		msg->kind = QUACK_MSG_QUERY;
		if (q_has_escape) {
			/* Allocate a fresh buffer; caller must free.  We
			 * stash the pointer in msg->q and indicate this
			 * is owned via a NUL-byte trick: callers free
			 * msg->q if msg->q != q_span_p.  In practice the
			 * caller frees the input buffer separately, so
			 * we LEAK here unless the caller calls a free
			 * helper.  Simpler: do the unescape on the
			 * caller side -- we just return a flag. */
			static __thread char *unesc_buf = NULL;
			static __thread size_t unesc_cap = 0;
			size_t out_n = 0;
			char *u = jp_string_dup_unesc(q_span_p, q_span_n,
			                              &out_n);
			if (!u) { msg->err = "json: bad escape"; return -1; }
			if (unesc_cap < out_n + 1) {
				char *nb = (char *)realloc(unesc_buf, out_n + 1);
				if (!nb) { free(u); msg->err = "oom"; return -1; }
				unesc_buf = nb;
				unesc_cap = out_n + 1;
			}
			memcpy(unesc_buf, u, out_n + 1);
			free(u);
			msg->q = unesc_buf;
			msg->q_len = out_n;
		} else {
			msg->q = q_span_p;
			msg->q_len = q_span_n;
		}
		msg->limit = limit;
		return 0;
	}
	if (saw_ping) { msg->kind = QUACK_MSG_PING; return 0; }
	if (saw_quit) { msg->kind = QUACK_MSG_QUIT; return 0; }
	msg->kind = QUACK_MSG_UNKNOWN;
	return 0;
}
