/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m13/test_lrlock.c -- verifies M13b left-right lock.
 */

#include <pthread.h>
#include <stdint.h>
#include <string.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_lrlock.h"
#include "xtc_int.h"

/* Protected data: a tiny dictionary of (key,value) pairs.  The op
 * descriptor is "set key=value". */
struct kv { int key; int value; };
struct dict { struct kv items[64]; int n; };

struct op_set { int key; int value; };

static void
apply_set(void *data, const void *op, size_t op_size)
{
	struct dict *d = data;
	const struct op_set *s = op;
	int i;
	(void)op_size;
	for (i = 0; i < d->n; i++) {
		if (d->items[i].key == s->key) {
			d->items[i].value = s->value;
			return;
		}
	}
	if (d->n < 64) { d->items[d->n].key = s->key; d->items[d->n].value = s->value; d->n++; }
}

static void
sync_dict(void *dst, const void *src, size_t sz)
{
	memcpy(dst, src, sz);
}

static MunitResult
test_lrlock_basic(const MunitParameter p[], void *d)
{
	xtc_lrlock_t *lr;
	const struct dict *rd;
	struct dict *wr;
	struct op_set s;
	(void)p; (void)d;

	munit_assert_int(xtc_lrlock_create(sizeof(struct dict), apply_set,
	    sync_dict, "kv", &lr), ==, XTC_OK);

	/* Reader sees an empty dict. */
	rd = xtc_lrlock_read_begin(lr);
	munit_assert_int(rd->n, ==, 0);
	xtc_lrlock_read_end(lr);

	/* Writer sets key=1,value=100. */
	wr = xtc_lrlock_write_begin(lr);
	munit_assert_not_null(wr);
	s.key = 1; s.value = 100;
	xtc_lrlock_apply_op(lr, &s, sizeof s);
	xtc_lrlock_publish(lr);
	xtc_lrlock_write_end(lr);

	rd = xtc_lrlock_read_begin(lr);
	munit_assert_int(rd->n, ==, 1);
	munit_assert_int(rd->items[0].key, ==, 1);
	munit_assert_int(rd->items[0].value, ==, 100);
	xtc_lrlock_read_end(lr);

	/* Update existing key. */
	wr = xtc_lrlock_write_begin(lr);
	s.key = 1; s.value = 999;
	xtc_lrlock_apply_op(lr, &s, sizeof s);
	xtc_lrlock_publish(lr);
	xtc_lrlock_write_end(lr);

	rd = xtc_lrlock_read_begin(lr);
	munit_assert_int(rd->n, ==, 1);
	munit_assert_int(rd->items[0].value, ==, 999);
	xtc_lrlock_read_end(lr);

	xtc_lrlock_destroy(lr);
	return MUNIT_OK;
}

/* Concurrent reads while writers commit. */
static xtc_lrlock_t *g_lr;
static int g_stop_readers;
static int g_inconsistent;

static void *
reader_thread(void *arg)
{
	(void)arg;
	while (!xtc_atomic_load_i32(&g_stop_readers, xtc_mo_seq_cst)) {
		const struct dict *r = xtc_lrlock_read_begin(g_lr);
		int i;
		/* Invariant: every item's value should be > 0. */
		for (i = 0; i < r->n; i++)
			if (r->items[i].value <= 0)
				xtc_atomic_fetch_add_i32(&g_inconsistent, 1,
				    xtc_mo_seq_cst);
		xtc_lrlock_read_end(g_lr);
	}
	return NULL;
}

static MunitResult
test_lrlock_concurrent(const MunitParameter p[], void *d)
{
	pthread_t readers[3];
	int i;
	struct op_set s;
	(void)p; (void)d;

	xtc_atomic_store_i32(&g_stop_readers, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_inconsistent, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_lrlock_create(sizeof(struct dict), apply_set,
	    sync_dict, "kv", &g_lr), ==, XTC_OK);

	/* Pre-populate. */
	{
		struct dict *wr = xtc_lrlock_write_begin(g_lr);
		(void)wr;
		s.key = 1; s.value = 1;
		xtc_lrlock_apply_op(g_lr, &s, sizeof s);
		xtc_lrlock_publish(g_lr);
		xtc_lrlock_write_end(g_lr);
	}

	for (i = 0; i < 3; i++) pthread_create(&readers[i], NULL, reader_thread, NULL);

	/* Bang on the lock with N writes. */
	for (i = 0; i < 100; i++) {
		struct dict *wr = xtc_lrlock_write_begin(g_lr);
		(void)wr;
		s.key = (i % 5) + 1; s.value = i + 1;     /* always positive */
		xtc_lrlock_apply_op(g_lr, &s, sizeof s);
		xtc_lrlock_publish(g_lr);
		xtc_lrlock_write_end(g_lr);
	}

	xtc_atomic_store_i32(&g_stop_readers, 1, xtc_mo_seq_cst);
	for (i = 0; i < 3; i++) pthread_join(readers[i], NULL);

	munit_assert_int(xtc_atomic_load_i32(&g_inconsistent, xtc_mo_seq_cst),
	    ==, 0);
	xtc_lrlock_destroy(g_lr);
	return MUNIT_OK;
}

/* ---- nested reads ---------------------------------------- */

static MunitResult
test_lrlock_nested_read(const MunitParameter p[], void *d)
{
	xtc_lrlock_t *lr;
	const struct dict *r1, *r2;
	struct op_set s;
	(void)p; (void)d;
	munit_assert_int(xtc_lrlock_create(sizeof(struct dict), apply_set,
	    sync_dict, "nested", &lr), ==, XTC_OK);

	/* Outer read */
	r1 = xtc_lrlock_read_begin(lr);
	munit_assert_not_null(r1);
	/* Nested read returns same idx. */
	r2 = xtc_lrlock_read_begin(lr);
	munit_assert_ptr_equal(r1, r2);

	xtc_lrlock_read_end(lr);   /* still inside outer */
	/* r1 still valid here */
	munit_assert_int(r1->n, ==, 0);
	xtc_lrlock_read_end(lr);   /* truly out */

	/* Now do a write while no readers active. */
	{
		struct dict *wr = xtc_lrlock_write_begin(lr);
		munit_assert_not_null(wr);
		s.key = 7; s.value = 70;
		xtc_lrlock_apply_op(lr, &s, sizeof s);
		xtc_lrlock_publish(lr);
		xtc_lrlock_write_end(lr);
	}

	r1 = xtc_lrlock_read_begin(lr);
	munit_assert_int(r1->n, ==, 1);
	munit_assert_int(r1->items[0].value, ==, 70);
	xtc_lrlock_read_end(lr);

	xtc_lrlock_destroy(lr);
	return MUNIT_OK;
}

/* ---- publish_full_sync (caller mutated state directly) ----- */

static MunitResult
test_lrlock_publish_full_sync(const MunitParameter p[], void *d)
{
	xtc_lrlock_t *lr;
	struct dict *wr;
	const struct dict *rd;
	(void)p; (void)d;
	munit_assert_int(xtc_lrlock_create(sizeof(struct dict), apply_set,
	    sync_dict, "fs", &lr), ==, XTC_OK);

	/* Direct mutation bypassing apply_op. */
	wr = xtc_lrlock_write_begin(lr);
	munit_assert_not_null(wr);
	wr->n = 3;
	wr->items[0].key = 10; wr->items[0].value = 100;
	wr->items[1].key = 20; wr->items[1].value = 200;
	wr->items[2].key = 30; wr->items[2].value = 300;
	xtc_lrlock_publish_full_sync(lr);
	xtc_lrlock_write_end(lr);

	rd = xtc_lrlock_read_begin(lr);
	munit_assert_int(rd->n, ==, 3);
	munit_assert_int(rd->items[1].value, ==, 200);
	xtc_lrlock_read_end(lr);

	/* And the OTHER copy is now also up-to-date so the next
	 * publish() round can use replay safely. */
	wr = xtc_lrlock_write_begin(lr);
	munit_assert_int(wr->n, ==, 3);   /* synced to write copy */
	munit_assert_int(wr->items[2].value, ==, 300);
	xtc_lrlock_write_end(lr);

	xtc_lrlock_destroy(lr);
	return MUNIT_OK;
}

/* ---- COW mode: lazy data[1] + MADV_FREE after publish ------ */

static MunitResult
test_lrlock_cow_basic(const MunitParameter p[], void *d)
{
	xtc_lrlock_t *lr;
	xtc_lrlock_opts_t o = { 0 };
	struct op_set s;
	const struct dict *rd;
	struct dict *wr;
	int i;
	(void)p; (void)d;
	o.name = "cow"; o.data_size = sizeof(struct dict);
	o.apply_fn = apply_set; o.sync_fn = sync_dict;
	o.flags = XTC_LRLOCK_COW;
	munit_assert_int(xtc_lrlock_create_ex(&o, &lr), ==, XTC_OK);

	/* Reader path works on the (single) copy. */
	rd = xtc_lrlock_read_begin(lr);
	munit_assert_int(rd->n, ==, 0);
	xtc_lrlock_read_end(lr);

	/* Several write cycles to exercise MADV_FREE / re-fill. */
	for (i = 0; i < 5; i++) {
		wr = xtc_lrlock_write_begin(lr);
		munit_assert_not_null(wr);
		s.key = i; s.value = i * 100 + 1;
		xtc_lrlock_apply_op(lr, &s, sizeof s);
		xtc_lrlock_publish(lr);
		xtc_lrlock_write_end(lr);
	}

	rd = xtc_lrlock_read_begin(lr);
	munit_assert_int(rd->n, ==, 5);
	munit_assert_int(rd->items[2].value, ==, 201);
	xtc_lrlock_read_end(lr);

	xtc_lrlock_destroy(lr);
	return MUNIT_OK;
}

static xtc_lrlock_t *g_cow_lr;
static int g_cow_stop;
static int g_cow_inconsistent;

static void *
cow_reader_thread(void *arg)
{
	(void)arg;
	while (!xtc_atomic_load_i32(&g_cow_stop, xtc_mo_seq_cst)) {
		const struct dict *r = xtc_lrlock_read_begin(g_cow_lr);
		int i;
		for (i = 0; i < r->n; i++)
			if (r->items[i].value <= 0)
				xtc_atomic_fetch_add_i32(&g_cow_inconsistent, 1,
				    xtc_mo_seq_cst);
		xtc_lrlock_read_end(g_cow_lr);
	}
	return NULL;
}

static MunitResult
test_lrlock_cow_concurrent(const MunitParameter p[], void *d)
{
	xtc_lrlock_opts_t o = { 0 };
	pthread_t readers[3];
	int i;
	struct op_set s;
	(void)p; (void)d;
	xtc_atomic_store_i32(&g_cow_stop, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_cow_inconsistent, 0, xtc_mo_seq_cst);
	o.name = "cowc"; o.data_size = sizeof(struct dict);
	o.apply_fn = apply_set; o.sync_fn = sync_dict;
	o.flags = XTC_LRLOCK_COW;
	munit_assert_int(xtc_lrlock_create_ex(&o, &g_cow_lr), ==, XTC_OK);

	/* Pre-populate. */
	{ struct dict *wr = xtc_lrlock_write_begin(g_cow_lr); (void)wr;
	  s.key = 1; s.value = 1;
	  xtc_lrlock_apply_op(g_cow_lr, &s, sizeof s);
	  xtc_lrlock_publish(g_cow_lr);
	  xtc_lrlock_write_end(g_cow_lr); }

	for (i = 0; i < 3; i++) pthread_create(&readers[i], NULL, cow_reader_thread, NULL);

	for (i = 0; i < 100; i++) {
		struct dict *wr = xtc_lrlock_write_begin(g_cow_lr); (void)wr;
		s.key = (i % 5) + 1; s.value = i + 2;
		xtc_lrlock_apply_op(g_cow_lr, &s, sizeof s);
		xtc_lrlock_publish(g_cow_lr);
		xtc_lrlock_write_end(g_cow_lr);
	}

	xtc_atomic_store_i32(&g_cow_stop, 1, xtc_mo_seq_cst);
	for (i = 0; i < 3; i++) pthread_join(readers[i], NULL);

	munit_assert_int(xtc_atomic_load_i32(&g_cow_inconsistent,
	                     xtc_mo_seq_cst),
	    ==, 0);
	xtc_lrlock_destroy(g_cow_lr);
	return MUNIT_OK;
}

/* ---- oplog growth ------------------------------------------ */

static MunitResult
test_lrlock_oplog_grow(const MunitParameter p[], void *d)
{
	xtc_lrlock_t *lr;
	xtc_lrlock_opts_t o = { 0 };
	struct op_set s;
	const struct dict *rd;
	int i;
	(void)p; (void)d;
	o.name = "grow"; o.data_size = sizeof(struct dict);
	o.apply_fn = apply_set; o.sync_fn = sync_dict;
	o.oplog_capacity = 64;   /* tiny; will grow */
	munit_assert_int(xtc_lrlock_create_ex(&o, &lr), ==, XTC_OK);

	{
		struct dict *wr = xtc_lrlock_write_begin(lr);
		(void)wr;
		for (i = 0; i < 64; i++) {
			s.key = i; s.value = i + 1;
			xtc_lrlock_apply_op(lr, &s, sizeof s);
		}
		xtc_lrlock_publish(lr);
		xtc_lrlock_write_end(lr);
	}

	rd = xtc_lrlock_read_begin(lr);
	munit_assert_int(rd->n, ==, 64);
	munit_assert_int(rd->items[63].value, ==, 64);
	xtc_lrlock_read_end(lr);

	xtc_lrlock_destroy(lr);
	return MUNIT_OK;
}

/*
 * An op the oplog cannot grow to hold must still reach both copies.
 * xtc_lrlock_apply_op returned without applying it, so the write was
 * lost from both.  The allocator fails realloc while the writer logs
 * more ops than the oplog has room for, once before the lock's first
 * publish and once after it; a second publish with no ops then reads
 * the other copy, which must match.
 */
static void *
lr_fail_realloc(void *q, size_t sz)
{
	(void)q;
	(void)sz;
	return NULL;
}

static void
lost_write(xtc_lrlock_t *lr, int base)
{
	struct __os_alloc_hook saved, failing;
	struct op_set s;
	int i;

	munit_assert_int(__os_alloc_get_hook(&saved), ==, XTC_OK);
	failing = saved;
	failing.realloc = lr_fail_realloc;
	munit_assert_not_null(xtc_lrlock_write_begin(lr));
	munit_assert_int(__os_alloc_set_hook(&failing), ==, XTC_OK);
	for (i = 0; i < 16; i++) {
		s.key = i;
		s.value = base + i;
		xtc_lrlock_apply_op(lr, &s, sizeof s);
	}
	munit_assert_int(__os_alloc_set_hook(&saved), ==, XTC_OK);
	xtc_lrlock_publish(lr);
	xtc_lrlock_write_end(lr);
}

static void
lost_check(xtc_lrlock_t *lr, int base)
{
	const struct dict *rd;
	int copy, i;

	for (copy = 0; copy < 2; copy++) {
		rd = xtc_lrlock_read_begin(lr);
		munit_assert_int(rd->n, ==, 16);
		for (i = 0; i < 16; i++)
			munit_assert_int(rd->items[i].value, ==, base + i);
		xtc_lrlock_read_end(lr);
		(void)xtc_lrlock_write_begin(lr); /* swap to the other copy */
		xtc_lrlock_publish(lr);
		xtc_lrlock_write_end(lr);
	}
}

static MunitResult
test_lrlock_oplog_oom(const MunitParameter p[], void *d)
{
	xtc_lrlock_t *lr;
	xtc_lrlock_opts_t o = { 0 };
	(void)p;
	(void)d;
	o.name = "oom";
	o.data_size = sizeof(struct dict);
	o.apply_fn = apply_set;
	o.sync_fn = sync_dict;
	o.oplog_capacity = 32; /* two ops; the third needs a grow */
	munit_assert_int(xtc_lrlock_create_ex(&o, &lr), ==, XTC_OK);
	lost_write(lr, 100); /* before the first publish */
	lost_check(lr, 100);
	lost_write(lr, 200); /* after it */
	lost_check(lr, 200);
	xtc_lrlock_destroy(lr);
	return MUNIT_OK;
}

/* ---- thread-churn slot reclamation (regression) -------------
 *
 * Before slot reclamation, each new thread consumed one of the
 * 4096 global reader slots permanently.  A process that recycled
 * more than 4096 reader threads exhausted the pool; thereafter
 * read_begin could not announce an epoch and a COW writer could
 * MADV_FREE a buffer out from under a still-reading thread.  This
 * test churns far more than 4096 short-lived reader threads through
 * one lock; with reclamation every read stays consistent and no
 * read_begin returns NULL.
 */

static xtc_lrlock_t  *g_churn_lr;
static int g_churn_null_begin;
static int g_churn_inconsistent;

static void *
churn_reader(void *arg)
{
	(void)arg;
	{
		const struct dict *r = xtc_lrlock_read_begin(g_churn_lr);
		if (r == NULL) {
			xtc_atomic_fetch_add_i32(&g_churn_null_begin, 1,
			    xtc_mo_seq_cst);
		} else {
			int i;
			for (i = 0; i < r->n; i++)
				if (r->items[i].value <= 0)
					xtc_atomic_fetch_add_i32(
					    &g_churn_inconsistent, 1,
					    xtc_mo_seq_cst);
			xtc_lrlock_read_end(g_churn_lr);
		}
	}
	return NULL;
}

static MunitResult
test_lrlock_thread_churn(const MunitParameter p[], void *d)
{
	struct op_set s;
	int round;
	(void)p; (void)d;

	xtc_atomic_store_i32(&g_churn_null_begin, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_churn_inconsistent, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_lrlock_create(sizeof(struct dict), apply_set,
	    sync_dict, "churn", &g_churn_lr), ==, XTC_OK);

	/* Seed one positive-valued item so the reader invariant
	 * (every value > 0) is meaningful. */
	{
		struct dict *wr = xtc_lrlock_write_begin(g_churn_lr);
		(void)wr;
		s.key = 1; s.value = 42;
		xtc_lrlock_apply_op(g_churn_lr, &s, sizeof s);
		xtc_lrlock_publish(g_churn_lr);
		xtc_lrlock_write_end(g_churn_lr);
	}

	/* 5000 short-lived reader threads, well past the 4096 slot cap,
	 * spawned and joined in small batches.  Without reclamation the
	 * 4097th read_begin would return NULL. */
	for (round = 0; round < 5000 / 8; round++) {
		pthread_t t[8];
		int i;
		for (i = 0; i < 8; i++)
			munit_assert_int(pthread_create(&t[i], NULL,
			    churn_reader, NULL), ==, 0);
		for (i = 0; i < 8; i++)
			pthread_join(t[i], NULL);
	}

	munit_assert_int(xtc_atomic_load_i32(&g_churn_null_begin,
	                     xtc_mo_seq_cst),
	    ==, 0);
	munit_assert_int(xtc_atomic_load_i32(&g_churn_inconsistent,
	                     xtc_mo_seq_cst),
	    ==, 0);

	xtc_lrlock_destroy(g_churn_lr);
	return MUNIT_OK;
}

/* ---- max_readers via opts ---------------------------------- */

static MunitResult
test_lrlock_max_readers(const MunitParameter p[], void *d)
{
	xtc_lrlock_t *lr;
	xtc_lrlock_opts_t o = { 0 };
	const struct dict *rd;
	(void)p; (void)d;
	o.name = "mr"; o.data_size = sizeof(struct dict);
	o.apply_fn = apply_set; o.sync_fn = sync_dict;
	o.max_readers = 16;
	munit_assert_int(xtc_lrlock_create_ex(&o, &lr), ==, XTC_OK);

	rd = xtc_lrlock_read_begin(lr);
	munit_assert_not_null(rd);
	xtc_lrlock_read_end(lr);

	xtc_lrlock_destroy(lr);
	return MUNIT_OK;
}

static MunitResult
test_alrlock_alias(const MunitParameter p[], void *d)
{
	/* xtc_alrlock_* is an exact alias of xtc_lrlock_*: create with the
	 * alias, write+publish, and read back through the plain family. */
	xtc_lrlock_t *lr;
	const struct dict *rd;
	void *w;
	struct op_set s = { 7, 42 };
	(void)p; (void)d;

	munit_assert_int(
	    xtc_alrlock_create(sizeof(struct dict), apply_set, sync_dict,
	        "a", &lr), ==, XTC_OK);

	w = xtc_lrlock_write_begin(lr);
	munit_assert_not_null(w);
	xtc_lrlock_apply_op(lr, &s, sizeof s);
	xtc_lrlock_publish(lr);        /* fiber-aware wait when in a fiber */
	xtc_lrlock_write_end(lr);

	rd = xtc_lrlock_read_begin(lr);
	munit_assert_not_null(rd);
	munit_assert_int(rd->n, ==, 1);
	munit_assert_int(rd->items[0].value, ==, 42);
	xtc_lrlock_read_end(lr);

	xtc_lrlock_destroy(lr);

	/* Also exercise the opts-taking alias xtc_alrlock_create_ex. */
	{
		xtc_lrlock_t *lr2;
		xtc_lrlock_opts_t o = { 0 };
		const struct dict *rd2;
		struct op_set s2 = { 3, 99 };
		void *w2;
		o.name = "aex";
		o.data_size = sizeof(struct dict);
		o.apply_fn = apply_set;
		o.sync_fn = sync_dict;
		munit_assert_int(xtc_alrlock_create_ex(&o, &lr2), ==, XTC_OK);
		w2 = xtc_lrlock_write_begin(lr2);
		munit_assert_not_null(w2);
		xtc_lrlock_apply_op(lr2, &s2, sizeof s2);
		xtc_lrlock_publish(lr2);
		xtc_lrlock_write_end(lr2);
		rd2 = xtc_lrlock_read_begin(lr2);
		munit_assert_not_null(rd2);
		munit_assert_int(rd2->items[0].value, ==, 99);
		xtc_lrlock_read_end(lr2);
		xtc_lrlock_destroy(lr2);
	}
	return MUNIT_OK;
}

/*
 * The op a replay hands apply_fn is aligned (2.8), as the caller's own
 * op is when xtc_lrlock_apply_op hands it over directly.  Each op is a
 * uint64_t and a long double followed by 0..7 more bytes (so the log's
 * entries land at every stride), and apply_fn reads both as typed
 * values.  Through v2026.12.04 a log entry was a 4-byte size, then the
 * op, so every replayed op sat at 4 (mod 8): UBSan's alignment check
 * fails the reads, and a strict-alignment host faults.  No sync_fn, so
 * both publishes replay.
 */
struct al_op {
	uint64_t    slot;
	long double v;
};
struct al_data { long double v[8]; };

static int g_al_applied, g_al_bad;

static void
al_apply(void *data, const void *op, size_t op_size)
{
	struct al_data *dd = data;
	const struct al_op *o = op;
	if (op_size < sizeof *o ||
	    (uintptr_t)op % _Alignof(struct al_op) != 0 || o->slot >= 8) {
		g_al_bad++;
		return;
	}
	dd->v[o->slot] = o->v;                /* the typed reads */
	g_al_applied++;
}

static MunitResult
test_lrlock_replay_aligned(const MunitParameter p[], void *d)
{
	xtc_lrlock_t *lr;
	xtc_lrlock_opts_t o = { 0 };
	union {
		struct al_op  op;
		unsigned char b[sizeof(struct al_op) + 8];
	} src;
	const struct al_data *rd;
	size_t off;
	(void)p; (void)d;
	g_al_applied = g_al_bad = 0;
	o.name = "aligned"; o.data_size = sizeof(struct al_data);
	o.apply_fn = al_apply;
	munit_assert_int(xtc_lrlock_create_ex(&o, &lr), ==, XTC_OK);
	(void)xtc_lrlock_write_begin(lr);
	for (off = 0; off < 8; off++) {
		memset(&src, 0, sizeof src);
		src.op.slot = off;
		src.op.v = (long double)off + 0.5L;
		xtc_lrlock_apply_op(lr, &src, sizeof src.op + off);
	}
	xtc_lrlock_publish(lr);
	xtc_lrlock_write_end(lr);
	rd = xtc_lrlock_read_begin(lr);
	munit_assert_true(rd->v[7] == 7.5L);
	xtc_lrlock_read_end(lr);
	xtc_lrlock_destroy(lr);
	munit_assert_int(g_al_bad, ==, 0);
	munit_assert_int(g_al_applied, >, 8);      /* some were replays */
	return MUNIT_OK;
}

/*
 * A lock without a sync_fn copies one copy over the other with memcpy
 * (2.9.1).  Three rounds, so a publish that left the stale copy behind
 * shows on the next one: a writer that changes the data directly and
 * publishes with publish_full_sync reads back 1, 2, 3, and so does one
 * that logs an op whose apply_fn makes the change (through 2.9.0 these
 * read 1, 1, 2 and 2, 2, 4: the first publish did not copy the read copy
 * into the write copy before replaying on it).
 */
static void
apply_inc(void *data, const void *op, size_t op_size)
{
	(void)op;
	(void)op_size;
	((struct dict *)data)->n++;
}

static MunitResult
test_lrlock_no_sync_fn(const MunitParameter p[], void *d)
{
	xtc_lrlock_t *lr;
	const struct dict *rd;
	struct dict *wr;
	int r;
	(void)p; (void)d;

	munit_assert_int(xtc_lrlock_create(sizeof(struct dict), NULL, NULL,
	    "nosync", &lr), ==, XTC_OK);
	for (r = 1; r <= 3; r++) {
		wr = xtc_lrlock_write_begin(lr);
		munit_assert_not_null(wr);
		munit_assert_int(wr->n, ==, r - 1);   /* the other copy caught up */
		wr->items[0].key = 3;
		wr->items[0].value = 30 * r;
		wr->n = r;
		xtc_lrlock_publish_full_sync(lr);
		xtc_lrlock_write_end(lr);
		rd = xtc_lrlock_read_begin(lr);
		munit_assert_int(rd->n, ==, r);
		munit_assert_int(rd->items[0].value, ==, 30 * r);
		xtc_lrlock_read_end(lr);
	}
	xtc_lrlock_destroy(lr);

	munit_assert_int(xtc_lrlock_create(sizeof(struct dict), apply_inc, NULL,
	    "nosync-op", &lr), ==, XTC_OK);
	for (r = 1; r <= 3; r++) {
		(void)xtc_lrlock_write_begin(lr);
		xtc_lrlock_apply_op(lr, "i", 1);
		xtc_lrlock_publish(lr);
		xtc_lrlock_write_end(lr);
		rd = xtc_lrlock_read_begin(lr);
		munit_assert_int(rd->n, ==, r);
		xtc_lrlock_read_end(lr);
	}
	xtc_lrlock_destroy(lr);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/lrlock_basic",      test_lrlock_basic,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/lrlock_concurrent", test_lrlock_concurrent, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/lrlock_nested_read", test_lrlock_nested_read, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/lrlock_publish_full_sync", test_lrlock_publish_full_sync, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/lrlock_cow_basic", test_lrlock_cow_basic, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/lrlock_cow_concurrent", test_lrlock_cow_concurrent, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/lrlock_oplog_grow", test_lrlock_oplog_grow, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/lrlock_oplog_oom", test_lrlock_oplog_oom, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/lrlock_max_readers", test_lrlock_max_readers, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/alrlock_alias", test_alrlock_alias, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/lrlock_thread_churn", test_lrlock_thread_churn, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/lrlock_replay_aligned", test_lrlock_replay_aligned, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/lrlock_no_sync_fn", test_lrlock_no_sync_fn, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m13/lrlock", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
