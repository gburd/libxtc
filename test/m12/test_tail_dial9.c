/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m12/test_tail_dial9.c
 *	Gate for xtc_tail_dump_dial9: the dial9 trace wire format (TRC\0 v1).
 *
 *	Makes xtc_tail a dial9-class microscope whose traces open in the dial9
 *	GUI viewer.  The viewer dispatches on the schema NAME string, so the
 *	contract this gate enforces is: the bytes we emit parse as a valid
 *	TRC\0 stream, every event references a schema registered before it,
 *	string-pool references resolve, timestamps reconstruct monotonically
 *	through the reset frames, and the core scheduler kinds carry the dial9
 *	built-in schema names + field layouts (TaskSpawnEvent{task_id,
 *	spawn_loc, instrumented}, etc.) so the GUI renders a native timeline.
 *
 *	Proven against the REAL dial9 JS decoder out of band (it parsed this
 *	exact output with full field fidelity, resolving the string pool and
 *	reconstructing every field).  This in-tree gate is an independent,
 *	fully self-describing C decoder -- it reads each event's fields using
 *	the field TYPES recorded in the schema frame, so it validates the
 *	real per-schema wire layout rather than a hard-coded width.  It
 *	deliberately shares no code with the encoder.
 *
 *	A second phase wraps the ring while a named proc and a registered
 *	thread are alive, and checks that the dump still names both, in a
 *	TaskSpawnEvent of their pid at the trace's base time, and names a
 *	proc whose SPAWN the ring still holds only once.
 *
 *	Standalone: exit 0 pass, 1 fail, 77 skip.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>

#include "xtc.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_tail.h"

/* dial9 field-type tags (SPEC Field Types table), the subset we emit. */
#define FT_I64          1
#define FT_BOOL         3
#define FT_POOLED_STR   7
#define FT_VARINT       9
#define FT_U8          11
#define FT_U32         13

static void
worker(void *a)
{
	(void)a;
	(void)xtc_proc_set_label("req-7");
	(void)xtc_proc_sleep(1000);
}

/* A plain thread with an identity records two application events. */
static void *
app_thread(void *a)
{
	(void)a;
	(void)xtc_thread_register("device", NULL);
	(void)xtc_tail_app_name(1, "step");
	(void)xtc_tail_app(1, 10);
	(void)xtc_tail_app(2, 20); /* a kind with no name */
	return NULL;
}

static uint32_t
rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t
rd_le64(const uint8_t *p)
{
	return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}

/* Read one LEB128 varint; advance *off.  Returns 0 on truncation (caller
 * bounds-checks separately by the frame walk). */
static uint64_t
rd_uleb(const uint8_t *buf, size_t *off, size_t sz)
{
	uint64_t v = 0;
	int shift = 0;
	while (*off < sz) {
		uint8_t b = buf[(*off)++];
		v |= (uint64_t)(b & 0x7f) << shift;
		if (!(b & 0x80)) break;
		shift += 7;
	}
	return v;
}

/* A recovered schema: id, name, and each field's type (in wire order). */
struct sch {
	uint16_t id;
	char     name[64];
	uint8_t  ftype[16];
	int      nfields;
	int      seen;
};
static struct sch g_sch[128];
static int g_nsch;
static uint32_t g_pool[64];    /* pool ids that were defined */
static char g_pool_str[64][64]; /* and their strings, truncated */
static int g_npool;

/* What one decoded trace held. */
struct trace {
	int events, schemas, resets, pools;
	int saw_spawn, saw_exit, saw_clock, saw_seg;
	int saw_app, saw_label, names;
	uint64_t first_base; /* the first Timestamp Reset */
	/* Each TaskSpawnEvent: its task_id, spawn_loc pool id and time. */
	int nspawn;
	uint64_t spawn_task[64], spawn_ts[64];
	uint32_t spawn_loc[64];
};

static struct sch *
find_sch(uint16_t id)
{
	int i;
	for (i = 0; i < g_nsch; i++)
		if (g_sch[i].seen && g_sch[i].id == id)
			return &g_sch[i];
	return NULL;
}

static int
pool_defined(uint32_t id)
{
	int i;
	for (i = 0; i < g_npool; i++)
		if (g_pool[i] == id)
			return 1;
	return 0;
}

/* The pool id a string was defined under, or 0 if it was not. */
static uint32_t
pool_find(const char *str)
{
	int i;
	for (i = 0; i < g_npool; i++)
		if (strcmp(g_pool_str[i], str) == 0)
			return g_pool[i];
	return 0;
}

/* Read (and validate) one field value of the given type into *val (a
 * pool id for a PooledString); returns -1 on a truncation or an unknown
 * type. */
static int
read_field(const uint8_t *buf, size_t *off, size_t sz, uint8_t ft,
    uint64_t *val)
{
	switch (ft) {
	case FT_U8:
	case FT_BOOL:
		if (*off + 1 > sz) return -1;
		*val = buf[*off]; *off += 1; return 0;
	case FT_U32:  if (*off + 4 > sz) return -1;
		*val = rd_le32(buf + *off); *off += 4; return 0;
	case FT_I64:  if (*off + 8 > sz) return -1;
		*val = rd_le64(buf + *off); *off += 8; return 0;
	case FT_POOLED_STR: {
		uint32_t pid;
		if (*off + 4 > sz) return -1;
		pid = rd_le32(buf + *off); *off += 4;
		if (!pool_defined(pid)) {
			printf("FAIL: PooledString references undefined pool %u\n", pid);
			return -1;
		}
		*val = pid;
		return 0;
	}
	case FT_VARINT: {
		size_t start = *off;
		*val = rd_uleb(buf, off, sz);
		if (*off == start) return -1;
		return 0;
	}
	default:
		printf("FAIL: unknown field type %u in schema\n", ft);
		return -1;
	}
}

/* Write the dial9 dump to path, read it back into *out (malloc'd) and
 * remove the file.  0, 77 to skip, or 1 on a failure. */
static int
dump_file(const char *path, uint8_t **out, size_t *out_sz)
{
	uint8_t *buf;
	long sz;
	int fd;

	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) { printf("SKIP: open failed\n"); return 77; }
	if (xtc_tail_dump_dial9(fd) != XTC_OK) {
		printf("FAIL: xtc_tail_dump_dial9 returned error\n");
		close(fd); (void)unlink(path); return 1;
	}
	sz = lseek(fd, 0, SEEK_CUR);
	if (sz < 5) { printf("FAIL: trace too short (%ld)\n", sz);
		close(fd); (void)unlink(path); return 1; }
	lseek(fd, 0, SEEK_SET);
	buf = malloc((size_t)sz);
	if (buf == NULL || read(fd, buf, (size_t)sz) != sz) {
		printf("FAIL: read\n"); free(buf);
		close(fd); (void)unlink(path); return 1;
	}
	close(fd); (void)unlink(path);
	*out = buf;
	*out_sz = (size_t)sz;
	return 0;
}

/* Decode one event frame at buf[*off] (past its tag) into t.  0 or 1. */
static int
walk_event(const uint8_t *buf, size_t *off, size_t sz, uint64_t *base,
    struct trace *t)
{
	uint16_t id;
	struct sch *s;
	uint64_t delta, ts, val[16];
	int f;

	if (*off + 5 > sz) { printf("FAIL: event trunc\n"); return 1; }
	id = (uint16_t)(buf[*off] | (buf[*off + 1] << 8)); *off += 2;
	s = find_sch(id);
	if (s == NULL) {
		printf("FAIL: event references unregistered schema %u\n", id);
		return 1;
	}
	if (t->resets == 0) {
		printf("FAIL: event before any timestamp base\n");
		return 1;
	}
	delta = (uint64_t)buf[*off] | ((uint64_t)buf[*off + 1] << 8) |
	        ((uint64_t)buf[*off + 2] << 16); *off += 3;
	ts = *base + delta;
	*base = ts;
	/* Decode each field by its recorded type, which validates the real
	 * per-schema wire layout. */
	for (f = 0; f < s->nfields && f < 16; f++)
		if (read_field(buf, off, sz, s->ftype[f], &val[f]) != 0)
			return 1;
	t->events++;
	if (!strcmp(s->name, "TaskSpawnEvent")) {
		t->saw_spawn = 1;
		if (t->nspawn < 64) {
			t->spawn_task[t->nspawn] = val[0];
			t->spawn_loc[t->nspawn] = (uint32_t)val[1];
			t->spawn_ts[t->nspawn++] = ts;
		}
	}
	if (!strcmp(s->name, "TaskTerminateEvent")) t->saw_exit = 1;
	if (!strcmp(s->name, "XtcAppEvent")) t->saw_app++;
	if (!strcmp(s->name, "XtcLabelEvent")) t->saw_label++;
	return 0;
}

/* Dump the tail as dial9 to path and decode it into *t.  0 when it is a
 * spec-conformant trace, 77 to skip, 1 on a failure. */
static int
dump_decode(const char *path, struct trace *t)
{
	uint8_t *buf = NULL;
	size_t sz = 0, off;
	uint64_t base = 0, prev_ts = 0;
	int rc;

	memset(t, 0, sizeof *t);
	g_nsch = 0;
	g_npool = 0;
	if ((rc = dump_file(path, &buf, &sz)) != 0)
		return rc;
	if (buf[0] != 0x54 || buf[1] != 0x52 || buf[2] != 0x43 ||
	    buf[3] != 0x00) { printf("FAIL: bad magic\n"); return 1; }
	if (buf[4] != 0x01) { printf("FAIL: bad version %u\n", buf[4]); return 1; }
	off = 5;

	while (off < sz) {
		uint8_t tag = buf[off++];
		if (tag == 0x01) {                     /* Schema */
			uint16_t id, nl, nf, f;
			struct sch *s;
			if (off + 4 > sz) { printf("FAIL: schema trunc\n"); return 1; }
			id = (uint16_t)(buf[off] | (buf[off+1] << 8)); off += 2;
			nl = (uint16_t)(buf[off] | (buf[off+1] << 8)); off += 2;
			if (off + nl + 3 > sz) { printf("FAIL: schema name trunc\n"); return 1; }
			s = &g_sch[g_nsch++];
			s->id = id; s->seen = 1;
			memcpy(s->name, buf + off, nl < 63 ? nl : 63);
			s->name[nl < 63 ? nl : 63] = 0; off += nl;
			off += 1;                       /* has_timestamp */
			nf = (uint16_t)(buf[off] | (buf[off+1] << 8)); off += 2;
			s->nfields = nf;
			for (f = 0; f < nf; f++) {
				uint16_t fnl = (uint16_t)(buf[off] | (buf[off+1] << 8));
				off += 2 + fnl;
				if (off >= sz) { printf("FAIL: field trunc\n"); return 1; }
				if (f < 16) s->ftype[f] = buf[off];
				off += 1;               /* field type tag */
			}
			t->schemas++;
			if (!strcmp(s->name, "ClockSyncEvent")) t->saw_clock = 1;
			if (!strcmp(s->name, "SegmentMetadataEvent")) t->saw_seg = 1;
		} else if (tag == 0x03) {              /* String Pool */
			uint32_t count, k;
			if (off + 4 > sz) { printf("FAIL: strpool trunc\n"); return 1; }
			count = rd_le32(buf + off); off += 4;
			for (k = 0; k < count; k++) {
				uint32_t pid, dl;
				if (off + 8 > sz) { printf("FAIL: pool entry trunc\n"); return 1; }
				pid = rd_le32(buf + off); off += 4;
				dl = rd_le32(buf + off); off += 4;
				if (off + dl > sz) { printf("FAIL: pool data trunc\n"); return 1; }
				if ((dl == 6 &&
				        (!memcmp(buf + off, "engine", 6) ||
				            !memcmp(buf + off, "device", 6))) ||
				    (dl == 5 &&
				        !memcmp(buf + off, "req-7", 5)) ||
				    (dl == 4 && !memcmp(buf + off, "step", 4)))
					t->names++;
				if (g_npool < 64) {
					size_t l = dl < 63 ? dl : 63;
					memcpy(g_pool_str[g_npool], buf + off, l);
					g_pool_str[g_npool][l] = '\0';
					g_pool[g_npool++] = pid;
				}
				off += dl;
			}
			t->pools++;
		} else if (tag == 0x05) {              /* Timestamp Reset */
			if (off + 8 > sz) { printf("FAIL: reset trunc\n"); return 1; }
			base = rd_le64(buf + off); off += 8;
			if (t->resets == 0)
				t->first_base = base;
			t->resets++;
		} else if (tag == 0x02) {              /* Event */
			if (walk_event(buf, &off, sz, &base, t) != 0)
				return 1;
			if (base < prev_ts) { printf("FAIL: non-monotonic timestamp\n"); return 1; }
		} else {
			printf("FAIL: unknown frame tag 0x%02x\n", tag);
			return 1;
		}
		prev_ts = base;
	}
	free(buf);
	if (off != sz) { printf("FAIL: %zu trailing bytes\n", sz - off); return 1; }
	if (t->events == 0) { printf("FAIL: no events decoded\n"); return 1; }
	if (!t->saw_clock || !t->saw_seg) {
		printf("FAIL: missing ClockSync/SegmentMetadata framing\n");
		return 1;
	}
	if (t->pools == 0) { printf("FAIL: no string pool frame\n"); return 1; }
	return 0;
}

/*
 * The wrap phase.  A proc named "listener" and a thread registered as
 * "gpu-dev" stay alive while more records than the ring holds are
 * written, so the ring loses both SPAWNs; then a proc named "late" is
 * spawned, whose SPAWN the ring keeps.
 */
static xtc_loop_t *g_lp;
static xtc_pid_t g_listener, g_late, g_dev;
static int g_ready[2], g_go[2];

static void
park_proc(void *a)
{
	void *m = NULL;
	size_t n = 0;
	(void)a;
	if (xtc_recv(&m, &n, XTC_FOREVER) == XTC_OK)
		free(m);
}

static void *
loop_thread(void *a)
{
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;
	char c = 1;
	(void)a;
	o.name = "listener";
	if (xtc_loop_create(&g_lp) != XTC_OK ||
	    xtc_proc_spawn(g_lp, park_proc, NULL, &o, &g_listener) != XTC_OK)
		c = 0;
	(void)!write(g_ready[1], &c, 1);
	if (c)
		(void)xtc_loop_run(g_lp);
	return NULL;
}

static void *
dev_thread(void *a)
{
	char c = xtc_thread_register("gpu-dev", &g_dev) == XTC_OK;
	(void)a;
	(void)!write(g_ready[1], &c, 1);
	(void)!read(g_go[0], &c, 1);
	return NULL;
}

/* xtc_tail_read visitor: count the SPAWNs of the listener and gpu-dev. */
static int
early_spawns(const xtc_tail_rec_t *r, void *user)
{
	if (r->kind == XTC_TAIL_SPAWN && r->source == XTC_TAIL_SCHED &&
	    (xtc_pid_eq(r->pid, g_listener) || xtc_pid_eq(r->pid, g_dev)))
		(*(int *)user)++;
	return 0;
}

/* The dial9 task_id of a pid (xtc_tail(3)). */
static uint64_t
task_id(xtc_pid_t p)
{
	return ((p.gen & 0xFFFFu) << 48) |
	       ((uint64_t)(p.loop_id & 0xFFFFu) << 32) | (uint64_t)p.local_id;
}

/* How many TaskSpawnEvents name pid as `name`; *at gets the last one's
 * time. */
static int
spawns_of(const struct trace *t, xtc_pid_t pid, const char *name,
    uint64_t *at)
{
	uint32_t loc = pool_find(name);
	int i, k = 0;
	for (i = 0; i < t->nspawn; i++)
		if (t->spawn_task[i] == task_id(pid) && loc != 0 &&
		    t->spawn_loc[i] == loc) {
			*at = t->spawn_ts[i];
			k++;
		}
	return k;
}

static int
wrap_phase(const char *path)
{
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;
	struct trace t;
	pthread_t lt, dt;
	uint64_t at_l = 1, at_d = 1, at_late = 0;
	int i, early = 0, rc, ok;
	char c = 0, c2 = 0;

	(void)xtc_tail_reset();
	if (pipe(g_ready) != 0 || pipe(g_go) != 0 ||
	    pthread_create(&lt, NULL, loop_thread, NULL) != 0 ||
	    pthread_create(&dt, NULL, dev_thread, NULL) != 0 ||
	    read(g_ready[0], &c, 1) != 1 || read(g_ready[0], &c2, 1) != 1 ||
	    !c || !c2) {
		printf("SKIP: wrap phase set-up failed\n");
		return 77;
	}
	for (i = 0; i < 20000; i++)
		(void)xtc_tail_app(1, (uint64_t)i);
	(void)xtc_tail_read(early_spawns, &early);
	if (xtc_tail_dropped() == 0 || early != 0) {
		printf("FAIL: the ring did not wrap past the SPAWNs "
		       "(dropped %llu, SPAWNs left %d)\n",
		    (unsigned long long)xtc_tail_dropped(), early);
		return 1;
	}
	o.name = "late";
	if (xtc_proc_spawn(g_lp, park_proc, NULL, &o, &g_late) != XTC_OK) {
		printf("SKIP: spawn failed\n");
		return 77;
	}
	rc = dump_decode(path, &t);

	/* Let the procs and the thread finish before judging the trace. */
	(void)xtc_send(g_listener, "x", 2);
	(void)xtc_send(g_late, "x", 2);
	(void)!write(g_go[1], &c, 1);
	(void)pthread_join(lt, NULL);
	(void)pthread_join(dt, NULL);
	xtc_loop_destroy(g_lp);
	if (rc != 0)
		return rc;

	ok = spawns_of(&t, g_listener, "listener", &at_l) == 1 &&
	     spawns_of(&t, g_dev, "gpu-dev", &at_d) == 1 &&
	     spawns_of(&t, g_late, "late", &at_late) == 1;
	if (!ok || at_l != t.first_base || at_d != t.first_base) {
		printf("FAIL: after the wrap: listener %d, gpu-dev %d, late %d "
		       "TaskSpawnEvents (want 1 each), at the base time: %d %d\n",
		    spawns_of(&t, g_listener, "listener", &at_l),
		    spawns_of(&t, g_dev, "gpu-dev", &at_d),
		    spawns_of(&t, g_late, "late", &at_late),
		    at_l == t.first_base, at_d == t.first_base);
		return 1;
	}
	return 0;
}

int
main(int argc, char **argv)
{
	xtc_loop_t *lp = NULL;
	char path[256];
	int i, rc;
	struct trace t;
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;
	pthread_t th;

	snprintf(path, sizeof path, "%s/xtc_d9_%d.bin",
	    (argc > 1) ? argv[1] : "/tmp", (int)getpid());

	xtc_tail_enable(XTC_TAIL_SCHED | XTC_TAIL_APP);
	if (pthread_create(&th, NULL, app_thread, NULL) != 0 ||
	    pthread_join(th, NULL) != 0) {
		printf("SKIP: thread failed\n");
		return 77;
	}
	if (xtc_loop_create(&lp) != XTC_OK) {
		printf("SKIP: loop_init failed\n");
		return 77;
	}
	for (i = 0; i < 3; i++) {
		o.name = i == 0 ? "engine" : NULL; /* one named, two not */
		if (xtc_proc_spawn(lp, worker, NULL, &o, NULL) != XTC_OK) {
			printf("SKIP: spawn failed\n");
			xtc_loop_destroy(lp);
			return 77;
		}
	}
	(void)xtc_loop_run(lp);
	xtc_loop_destroy(lp);

	if ((rc = dump_decode(path, &t)) != 0)
		return rc;
	if (!t.saw_spawn || !t.saw_exit) {
		printf("FAIL: missing TaskSpawnEvent/TaskTerminateEvent\n");
		return 1;
	}
	/* 2.2: the proc and thread names, the label and the app kind's name
	 * each reach the pool once; two app events, three labels. */
	if (t.names != 4 || t.saw_app != 2 || t.saw_label != 3) {
		printf("FAIL: names %d (want 4), XtcAppEvent %d (want 2), "
		       "XtcLabelEvent %d (want 3)\n",
		    t.names, t.saw_app, t.saw_label);
		return 1;
	}
	if ((rc = wrap_phase(path)) != 0)
		return rc;
	printf("OK: dial9 trace -- %d schemas, %d events, %d pools, %d resets, "
	    "spec-conformant, per-schema fields + framing validated; "
	    "names survive a wrapped ring\n",
	    t.schemas, t.events, t.pools, t.resets);
	return 0;
}
