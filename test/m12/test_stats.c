/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * test/m12/test_stats.c -- xtc_stats verification.
 */

#include "munit.h"
#include "xtc.h"
#include "xtc_stats.h"
#include "xtc_int.h"

#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---- counter ---- */

static MunitResult
test_counter_basic(const MunitParameter p[], void *d)
{
	xtc_counter_t *c;
	(void)p; (void)d;
	munit_assert_int(xtc_counter_create("test.c", &c), ==, XTC_OK);
	munit_assert_uint64(xtc_counter_read(c), ==, 0);
	xtc_counter_inc(c);
	munit_assert_uint64(xtc_counter_read(c), ==, 1);
	xtc_counter_add(c, 100);
	munit_assert_uint64(xtc_counter_read(c), ==, 101);
	xtc_counter_destroy(c);
	return MUNIT_OK;
}

#define N_THREADS  8
#define N_INC      100000

static xtc_counter_t *g_concurrent_c;

static void *
inc_worker(void *arg)
{
	int n = (int)(intptr_t)arg;
	int i;
	for (i = 0; i < n; i++) xtc_counter_inc(g_concurrent_c);
	return NULL;
}

static MunitResult
test_counter_concurrent(const MunitParameter p[], void *d)
{
	pthread_t th[N_THREADS];
	int i;
	(void)p; (void)d;
	munit_assert_int(xtc_counter_create("test.cc", &g_concurrent_c), ==,
	    XTC_OK);
	for (i = 0; i < N_THREADS; i++)
		pthread_create(&th[i], NULL, inc_worker,
		    (void *)(intptr_t)N_INC);
	for (i = 0; i < N_THREADS; i++) pthread_join(th[i], NULL);
	munit_assert_uint64(xtc_counter_read(g_concurrent_c), ==,
	    (uint64_t)N_THREADS * N_INC);
	xtc_counter_destroy(g_concurrent_c);
	return MUNIT_OK;
}

/* ---- gauge ---- */

static MunitResult
test_gauge_basic(const MunitParameter p[], void *d)
{
	xtc_gauge_t *g;
	(void)p; (void)d;
	munit_assert_int(xtc_gauge_create("test.g", &g), ==, XTC_OK);
	munit_assert_int64(xtc_gauge_read(g), ==, 0);
	xtc_gauge_set(g, 42);
	munit_assert_int64(xtc_gauge_read(g), ==, 42);
	xtc_gauge_add(g, -10);
	munit_assert_int64(xtc_gauge_read(g), ==, 32);
	xtc_gauge_destroy(g);
	return MUNIT_OK;
}

/* ---- histogram ---- */

static MunitResult
test_hist_basic(const MunitParameter p[], void *d)
{
	xtc_hist_t *h;
	int i;
	int64_t p50, p99;
	(void)p; (void)d;
	munit_assert_int(xtc_hist_create("test.h", &h), ==, XTC_OK);
	munit_assert_uint64(xtc_hist_count(h), ==, 0);

	/* Record 1..1000 (microseconds expressed as ns). */
	for (i = 1; i <= 1000; i++)
		xtc_hist_record(h, (int64_t)i * 1000);

	munit_assert_uint64(xtc_hist_count(h), ==, 1000);
	p50 = xtc_hist_quantile(h, 0.50);
	p99 = xtc_hist_quantile(h, 0.99);
	/* p50 should be near 500us; p99 near 990us.  Tolerate the
	 * histogram's bucketing imprecision. */
	munit_assert_int64(p50, >, 100000);
	munit_assert_int64(p50, <, 1000000);
	munit_assert_int64(p99, >=, p50);

	xtc_hist_destroy(h);
	return MUNIT_OK;
}

/* ---- dist (mergeable online mean/variance) ---- */

static MunitResult
test_dist_basic(const MunitParameter p[], void *d)
{
	/* Textbook Welford set: mean 5, population variance 4. */
	static const double sample[] = { 2, 4, 4, 4, 5, 5, 7, 9 };
	xtc_dist_t *dist;
	size_t i;
	(void)p; (void)d;
	munit_assert_int(xtc_dist_create("test.d", &dist), ==, XTC_OK);

	/* (c) empty dist: no divide-by-zero, all zero. */
	munit_assert_uint64(xtc_dist_count(dist), ==, 0);
	munit_assert_double(xtc_dist_mean(dist), ==, 0.0);
	munit_assert_double(xtc_dist_variance(dist), ==, 0.0);
	munit_assert_double(xtc_dist_stddev(dist), ==, 0.0);

	/* (d) count<2 variance is 0.0. */
	xtc_dist_record(dist, 42.0);
	munit_assert_uint64(xtc_dist_count(dist), ==, 1);
	munit_assert_double(xtc_dist_mean(dist), ==, 42.0);
	munit_assert_double(xtc_dist_variance(dist), ==, 0.0);

	xtc_dist_destroy(dist);

	/* (a) known sequence: mean/variance/stddev to a small epsilon. */
	munit_assert_int(xtc_dist_create("test.d2", &dist), ==, XTC_OK);
	for (i = 0; i < sizeof sample / sizeof sample[0]; i++)
		xtc_dist_record(dist, sample[i]);
	munit_assert_uint64(xtc_dist_count(dist), ==, 8);
	munit_assert_double_equal(xtc_dist_mean(dist), 5.0, 9);
	munit_assert_double_equal(xtc_dist_variance(dist), 4.0, 9);
	munit_assert_double_equal(xtc_dist_stddev(dist), 2.0, 9);
	xtc_dist_destroy(dist);
	xtc_dist_destroy(NULL);   /* NULL no-op */
	return MUNIT_OK;
}

#define N_DIST_THREADS  8
#define N_DIST_REC      50000

static xtc_dist_t *g_concurrent_d;

static void *
dist_worker(void *arg)
{
	int n = (int)(intptr_t)arg;
	int i;
	/* Every thread records the same constant so the merged mean is
	 * exactly that constant and the variance is exactly 0 regardless
	 * of how the samples land across shards -- a clean merge oracle. */
	for (i = 0; i < n; i++) xtc_dist_record(g_concurrent_d, 10.0);
	return NULL;
}

static MunitResult
test_dist_concurrent(const MunitParameter p[], void *d)
{
	pthread_t th[N_DIST_THREADS];
	int i;
	(void)p; (void)d;
	munit_assert_int(xtc_dist_create("test.dc", &g_concurrent_d), ==,
	    XTC_OK);
	for (i = 0; i < N_DIST_THREADS; i++)
		pthread_create(&th[i], NULL, dist_worker,
		    (void *)(intptr_t)N_DIST_REC);
	for (i = 0; i < N_DIST_THREADS; i++) pthread_join(th[i], NULL);
	/* (b) count is exact under contention; mean is the constant,
	 * variance ~0 -- proves the Chan merge is correct across shards. */
	munit_assert_uint64(xtc_dist_count(g_concurrent_d), ==,
	    (uint64_t)N_DIST_THREADS * N_DIST_REC);
	munit_assert_double_equal(xtc_dist_mean(g_concurrent_d), 10.0, 9);
	munit_assert_double(xtc_dist_variance(g_concurrent_d), <, 1e-9);
	xtc_dist_destroy(g_concurrent_d);
	return MUNIT_OK;
}

/* ---- iteration ---- */

struct visit_count { int n; };

static int
__count_visit(const char *name, xtc_metric_kind_t kind,
    const void *handle, void *user)
{
	struct visit_count *c = user;
	(void)name; (void)kind; (void)handle;
	c->n++;
	return 0;
}

static MunitResult
test_iterate(const MunitParameter p[], void *d)
{
	xtc_counter_t *c1, *c2;
	xtc_gauge_t   *g1;
	xtc_hist_t    *h1;
	xtc_dist_t    *d1;
	struct visit_count vc = { 0 };
	(void)p; (void)d;
	munit_assert_int(xtc_counter_create("it.c1", &c1), ==, XTC_OK);
	munit_assert_int(xtc_counter_create("it.c2", &c2), ==, XTC_OK);
	munit_assert_int(xtc_gauge_create  ("it.g1", &g1), ==, XTC_OK);
	munit_assert_int(xtc_hist_create   ("it.h1", &h1), ==, XTC_OK);
	munit_assert_int(xtc_dist_create   ("it.d1", &d1), ==, XTC_OK);

	munit_assert_int(xtc_metrics_iterate(__count_visit, &vc), >=, 5);
	munit_assert_int(vc.n, >=, 5);

	xtc_counter_destroy(c1);
	xtc_counter_destroy(c2);
	xtc_gauge_destroy(g1);
	xtc_hist_destroy(h1);
	xtc_dist_destroy(d1);
	return MUNIT_OK;
}

/* ---- prometheus dump ---- */

/*
 * Check a page against the Prometheus text format (0.0.4) the way a
 * scraper reads it: every sample name matches [a-zA-Z_:][a-zA-Z0-9_:]*
 * and belongs to the family the last # TYPE named, with only the
 * suffixes that type allows; a histogram's buckets are cumulative
 * (never decreasing, le ascending), end in le="+Inf", and that bucket
 * equals _count.  (promtool check metrics agrees on every page the
 * tests here produce; it is not a build dependency.)
 */
static int
prom_name_ok(const char *a, size_t n)
{
	size_t i;
	if (n == 0 || (a[0] >= '0' && a[0] <= '9'))
		return 0;
	for (i = 0; i < n; i++)
		if (!((a[i] >= 'a' && a[i] <= 'z') ||
		        (a[i] >= 'A' && a[i] <= 'Z') ||
		        (a[i] >= '0' && a[i] <= '9') || a[i] == '_' ||
		        a[i] == ':'))
			return 0;
	return 1;
}

static void
prom_check(const char *page)
{
	char fam[128] = "", type[16] = "", name[160], series[256] = "";
	const char *l = page, *e, *sp;
	double last_le = -1.0, le;
	unsigned long long last_cum = 0, cum, inf = 0, count;
	int saw_inf = 0, in_hist = 0;
	size_t nl;

	while (*l != '\0') {
		e = strchr(l, '\n');
		munit_assert_not_null(e); /* every line ends in a newline */
		if (strncmp(l, "# TYPE ", 7) == 0) {
			if (in_hist)
				munit_assert_true(saw_inf);
			munit_assert_int(sscanf(l, "# TYPE %127s %15s", fam,
			                     type),
			    ==, 2);
			munit_assert_true(prom_name_ok(fam, strlen(fam)));
			munit_assert_true(strcmp(type, "counter") == 0 ||
			    strcmp(type, "gauge") == 0 ||
			    strcmp(type, "histogram") == 0 ||
			    strcmp(type, "summary") == 0);
			in_hist = strcmp(type, "histogram") == 0;
			last_le = -1.0;
			last_cum = 0;
			saw_inf = 0;
		} else if (strncmp(l, "# HELP ", 7) == 0) {
			munit_assert_true(
			    prom_name_ok(l + 7, strcspn(l + 7, " ")));
		} else {
			sp = l + strcspn(l, "{ ");
			nl = (size_t)(sp - l);
			munit_assert_size(nl, <, sizeof name);
			memcpy(name, l, nl);
			name[nl] = '\0';
			munit_assert_true(prom_name_ok(name, nl));
			munit_assert_size(strlen(fam), >, 0);
			munit_assert_int(strncmp(name, fam, strlen(fam)), ==,
			    0);
			if (strcmp(type, "counter") == 0 ||
			    strcmp(type, "gauge") == 0)
				munit_assert_string_equal(name, fam);
			else if (strcmp(type, "summary") == 0)
				munit_assert_true(
				    strcmp(name + strlen(fam), "_sum") == 0 ||
				    strcmp(name + strlen(fam), "_count") == 0);
			else if (strcmp(name + strlen(fam), "_bucket") == 0) {
				/* A labelled family's bucket has its labels
				 * before le; a new label set starts a new
				 * series. */
				const char *le_at = strstr(sp, "le=\"");
				size_t ln;
				munit_assert_not_null(le_at);
				ln = (size_t)(le_at - sp);
				if (ln != strlen(series) ||
				    strncmp(sp, series, ln) != 0) {
					munit_assert_true(ln < sizeof series);
					memcpy(series, sp, ln);
					series[ln] = '\0';
					last_le = -1.0;
					last_cum = 0;
					saw_inf = 0;
				}
				munit_assert_false(saw_inf);
				if (strncmp(le_at, "le=\"+Inf\"} ", 11) == 0) {
					munit_assert_int(sscanf(le_at + 11, "%llu",
					                     &cum),
					    ==, 1);
					saw_inf = 1;
					inf = cum;
				} else {
					munit_assert_int(
					    sscanf(le_at, "le=\"%lf\"} %llu", &le,
					        &cum),
					    ==, 2);
					munit_assert_true(le > last_le);
					last_le = le;
				}
				munit_assert_true(cum >= last_cum);
				last_cum = cum;
			} else if (strcmp(name + strlen(fam), "_count") == 0) {
				munit_assert_true(saw_inf);
				if (*sp == '{')
					sp = strchr(sp, '}') + 1;
				munit_assert_int(sscanf(sp, " %llu", &count),
				    ==, 1);
				munit_assert_ullong(count, ==, inf);
			} else {
				munit_assert_string_equal(name + strlen(fam),
				    "_sum");
				munit_assert_true(saw_inf);
			}
		}
		l = e + 1;
	}
	if (in_hist)
		munit_assert_true(saw_inf);
}

static int
collect_page(const char *buf, size_t len, void *user)
{
	char **out = user;
	munit_assert_size(strlen(buf), ==, len);
	*out = malloc(len + 1);
	munit_assert_not_null(*out);
	memcpy(*out, buf, len + 1);
	return 0;
}

static int
refuse_page(const char *buf, size_t len, void *user)
{
	(void)buf;
	(void)len;
	(void)user;
	return -1;
}

/* vLLM's TTFT bucket bounds (seconds): the le labels a dashboard keys
 * on must come out exactly so, and a value on a bound counts in it. */
static const double TTFT[] = { 0.001, 0.005, 0.01, 0.02, 0.04, 0.06, 0.08, 0.1,
	0.25, 0.5, 0.75, 1.0, 2.5, 5.0, 7.5, 10.0, 20.0, 40.0, 80.0, 160.0,
	640.0, 2560.0 };

struct bucket_rec {
	int n;
	double lo[4], hi[4];
	uint64_t c[4];
};

static int
bucket_cb(double lower, double upper, uint64_t count, void *user)
{
	struct bucket_rec *r = user;
	if (r->n < 4) {
		r->lo[r->n] = lower;
		r->hi[r->n] = upper;
		r->c[r->n] = count;
	}
	r->n++;
	return 0;
}

static MunitResult
test_hist_bounds(const MunitParameter p[], void *d)
{
	static const double bad1[] = { 1.0, 1.0 }, bad2[] = { -1.0 };
	xtc_hist_t *h, *bad;
	char *page = NULL;
	double nan = NAN;
	struct bucket_rec r;
	(void)p;
	(void)d;

	munit_assert_int(xtc_hist_create_bounds("ttft", TTFT, 0, &bad), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_hist_create_bounds("ttft", TTFT, 65, &bad), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_hist_create_bounds("ttft", bad1, 2, &bad), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_hist_create_bounds("ttft", bad2, 1, &bad), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_hist_create_bounds("ttft", &nan, 1, &bad), ==,
	    XTC_E_INVAL);
	munit_assert_int(
	    xtc_hist_create_bounds("vllm:time_to_first_token_seconds", TTFT,
	        (int)(sizeof TTFT / sizeof TTFT[0]), &h),
	    ==, XTC_OK);
	munit_assert_int(xtc_metrics_set_help(h,
	                     "Histogram of time to first token in seconds."),
	    ==, XTC_OK);

	xtc_hist_record_value(h, 0.003);  /* (0.001, 0.005] */
	xtc_hist_record_value(h, 0.005);  /* on a bound: le="0.005" */
	xtc_hist_record_value(h, 0.3);    /* (0.25, 0.5] */
	xtc_hist_record_value(h, 3000.0); /* above every bound: +Inf only */
	xtc_hist_record_value(h, -2.0);   /* counts as 0: le="0.001" */
	xtc_hist_record(h, 2);            /* an integer: (1.0, 2.5] */
	munit_assert_uint64(xtc_hist_count(h), ==, 6);
	munit_assert_double_equal(xtc_hist_sum(h), 3002.308, 9);
	munit_assert_int64(xtc_hist_quantile(h, 0.5), ==, 0);
	munit_assert_int64(xtc_hist_max(h), ==, 0);

	memset(&r, 0, sizeof r);
	munit_assert_int(xtc_hist_iterate(h, bucket_cb, &r), ==, 23);
	munit_assert_double(r.lo[0], ==, 0.0);
	munit_assert_double(r.hi[0], ==, 0.001);
	munit_assert_uint64(r.c[0], ==, 1);
	munit_assert_double(r.lo[1], ==, 0.001);
	munit_assert_uint64(r.c[1], ==, 2);

	munit_assert_int(xtc_metrics_write_prometheus(collect_page, &page), >,
	    0);
	munit_assert_not_null(page);
	munit_assert_not_null(strstr(page,
	    "# HELP vllm:time_to_first_token_seconds Histogram of time to "
	    "first token in seconds.\n"
	    "# TYPE vllm:time_to_first_token_seconds histogram\n"
	    "vllm:time_to_first_token_seconds_bucket{le=\"0.001\"} 1\n"
	    "vllm:time_to_first_token_seconds_bucket{le=\"0.005\"} 3\n"
	    "vllm:time_to_first_token_seconds_bucket{le=\"0.01\"} 3\n"));
	munit_assert_not_null(strstr(page,
	    "vllm:time_to_first_token_seconds_bucket{le=\"0.5\"} 4\n"));
	munit_assert_not_null(strstr(page,
	    "vllm:time_to_first_token_seconds_bucket{le=\"2.5\"} 5\n"));
	munit_assert_not_null(strstr(page,
	    "vllm:time_to_first_token_seconds_bucket{le=\"2560.0\"} 5\n"
	    "vllm:time_to_first_token_seconds_bucket{le=\"+Inf\"} 6\n"
	    "vllm:time_to_first_token_seconds_sum 3002.308\n"
	    "vllm:time_to_first_token_seconds_count 6\n"));
	prom_check(page);
	free(page);
	xtc_hist_destroy(h);
	return MUNIT_OK;
}

static MunitResult
test_hist_sum_quantiles_scale(const MunitParameter p[], void *d)
{
	static const double qs[3] = { 0.5, 0.99, 1.0 };
	xtc_hist_t *h;
	xtc_counter_t *c;
	char *page = NULL;
	int64_t v[3];
	uint64_t n = 0;
	struct bucket_rec r;
	int i;
	(void)p;
	(void)d;

	munit_assert_int(xtc_hist_create("req.latency-seconds", &h), ==,
	    XTC_OK);
	for (i = 1; i <= 1000; i++)
		xtc_hist_record(h, (int64_t)i * 1000);
	xtc_hist_record(h, -7); /* counts as 0, in bucket 0 and the sum */
	munit_assert_double(xtc_hist_sum(h), ==, 500500000.0);

	/* One merge answers several quantiles, the same as one at a time. */
	munit_assert_int(xtc_hist_quantiles(h, qs, 3, v, &n), ==, XTC_OK);
	munit_assert_uint64(n, ==, 1001);
	for (i = 0; i < 3; i++)
		munit_assert_int64(v[i], ==, xtc_hist_quantile(h, qs[i]));
	munit_assert_int64(v[2], ==, 1000000);
	munit_assert_int(xtc_hist_quantiles(h, NULL, 0, NULL, &n), ==, XTC_OK);
	munit_assert_int(xtc_hist_quantiles(h, NULL, 1, v, NULL), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_hist_quantiles(NULL, qs, 1, v, NULL), ==,
	    XTC_E_INVAL);

	/* Non-empty buckets only, lowest first, (lower, upper]. */
	memset(&r, 0, sizeof r);
	munit_assert_int(xtc_hist_iterate(h, bucket_cb, &r), >, 2);
	munit_assert_double(r.lo[0], ==, 0.0);
	munit_assert_double(r.hi[0], ==, 1.0);
	munit_assert_uint64(r.c[0], ==, 1);
	munit_assert_double(r.lo[1], ==, 991.0); /* 1000 is in [992, 1023] */
	munit_assert_double(r.hi[1], ==, 1023.0);
	munit_assert_uint64(r.c[1], ==, 1);
	munit_assert_int(xtc_hist_iterate(h, NULL, NULL), ==, XTC_E_INVAL);

	/* Nanoseconds exposed in seconds: bounds and sum scale, the
	 * recorded values do not. */
	munit_assert_int(xtc_hist_set_scale(h, 0.0), ==, XTC_E_INVAL);
	munit_assert_int(xtc_hist_set_scale(h, 1e-9), ==, XTC_OK);
	munit_assert_int(xtc_counter_create("req.total", &c), ==, XTC_OK);
	munit_assert_int(xtc_metrics_set_help(c, "a\\b\nc"), ==, XTC_OK);
	munit_assert_int(xtc_metrics_set_help(&n, "x"), ==, XTC_E_NOTFOUND);
	munit_assert_int(xtc_metrics_set_help(NULL, "x"), ==, XTC_E_INVAL);
	munit_assert_int(xtc_metrics_write_prometheus(collect_page, &page), >,
	    0);
	munit_assert_not_null(strstr(page,
	    "# TYPE req_latency_seconds histogram\n"
	    "req_latency_seconds_bucket{le=\"1e-09\"} 1\n"
	    "req_latency_seconds_bucket{le=\"1.023e-06\"} 2\n"));
	munit_assert_not_null(strstr(page,
	    "req_latency_seconds_bucket{le=\"+Inf\"} 1001\n"
	    "req_latency_seconds_sum 0.5005\n"
	    "req_latency_seconds_count 1001\n"));
	/* Help text escapes backslash and newline. */
	munit_assert_not_null(strstr(page,
	    "# HELP req_total a\\\\b\\nc\n# TYPE req_total counter\n"));
	munit_assert_int64(xtc_hist_quantile(h, 1.0), ==, 1000000);
	prom_check(page);
	free(page);
	munit_assert_int(xtc_metrics_write_prometheus(refuse_page, NULL), ==,
	    XTC_E_IO);
	munit_assert_int(xtc_metrics_write_prometheus(NULL, NULL), ==,
	    XTC_E_INVAL);
	xtc_counter_destroy(c);
	xtc_hist_destroy(h);
	return MUNIT_OK;
}

/*
 * xtc_runtime_set_metrics: off, the page holds only what the program
 * registered; on, it adds a loop family with one sample per live loop
 * (labelled with the loop's id) and the blocking pool's families, and
 * the page still parses.  A loop that has run shows its tasks.
 */
/* A proc that records its loop's id (pid.loop_id, the metrics label). */
static int g_rt_id = -1;

static void
rt_proc(void *arg)
{
	(void)arg;
	g_rt_id = (int)xtc_self().loop_id;
}

static MunitResult
test_runtime_metrics(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	char *page = NULL, want[96];
	int on = -1;
	(void)p;
	(void)d;

	munit_assert_int(xtc_runtime_get_metrics(NULL), ==, XTC_E_INVAL);
	munit_assert_int(xtc_runtime_get_metrics(&on), ==, XTC_OK);
	munit_assert_int(on, ==, 0);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, rt_proc, NULL, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_metrics_write_prometheus(collect_page, &page),
	    >=, 0);
	munit_assert_null(strstr(page, "xtc_loop_"));
	free(page);

	munit_assert_int(xtc_runtime_set_metrics(1), ==, XTC_OK);
	munit_assert_int(xtc_runtime_get_metrics(&on), ==, XTC_OK);
	munit_assert_int(on, ==, 1);
	munit_assert_int(xtc_metrics_write_prometheus(collect_page, &page),
	    >=, 16);
	munit_assert_int(g_rt_id, >, 0);
	(void)snprintf(want, sizeof want,
	    "xtc_loop_tasks_run_total{loop=\"%d\"} ", g_rt_id);
	munit_assert_not_null(strstr(page, want));
	munit_assert_not_null(strstr(page,
	    "# TYPE xtc_loop_busy_seconds_total counter\n"));
	munit_assert_not_null(strstr(page, "\nxtc_blocking_queued 0\n"));
	prom_check(page);
	free(page);

	/* A destroyed loop leaves the page. */
	xtc_loop_destroy(loop);
	munit_assert_int(xtc_metrics_write_prometheus(collect_page, &page),
	    >=, 16);
	munit_assert_null(strstr(page, want));
	free(page);
	munit_assert_int(xtc_runtime_set_metrics(0), ==, XTC_OK);
	return MUNIT_OK;
}

static MunitResult
test_dump_prometheus(const MunitParameter p[], void *d)
{
	xtc_counter_t *c;
	xtc_gauge_t   *g;
	int pipefd[2];
	char buf[1024] = {0};
	ssize_t n;
	(void)p; (void)d;
	munit_assert_int(pipe(pipefd), ==, 0);
	munit_assert_int(xtc_counter_create("prom.c", &c), ==, XTC_OK);
	munit_assert_int(xtc_gauge_create  ("prom.g", &g), ==, XTC_OK);
	xtc_counter_add(c, 7);
	xtc_gauge_set(g, 99);

	munit_assert_int(xtc_metrics_dump_prometheus(pipefd[1]), >, 0);
	close(pipefd[1]);

	n = read(pipefd[0], buf, sizeof buf - 1);
	munit_assert_size((size_t)n, >, 0);
	/* '.' is not allowed in a Prometheus name: it becomes '_'. */
	munit_assert_ptr_not_null(
	    strstr(buf, "# TYPE prom_c counter\nprom_c 7\n"));
	munit_assert_ptr_not_null(
	    strstr(buf, "# TYPE prom_g gauge\nprom_g 99\n"));
	munit_assert_null(strstr(buf, "prom.c"));
	prom_check(buf);

	close(pipefd[0]);
	xtc_counter_destroy(c);
	xtc_gauge_destroy(g);
	return MUNIT_OK;
}

/*
 * Labelled families (2.4): a counter, gauge and histogram family each
 * render as one family -- one HELP, one TYPE -- with a labelled sample
 * per child; a repeated tuple returns the same child; a value with a
 * quote, backslash and newline is escaped; the cardinality bound
 * refuses new tuples and keeps the old ones; destroy removes the
 * family.  XTC_STATS_PAGE, when set, names a file the page is written
 * to (for promtool check metrics).
 */
static MunitResult
test_metric_family(const MunitParameter p[], void *d)
{
	static const char *const sl[] = { "status", "method" };
	static const char *const dl[] = { "device" };
	static const double b3[] = { 0.1, 1.0, 10.0 };
	static const char *const bad_le[] = { "le" };
	static const char *const bad_dup[] = { "a", "a" };
	static const char *const bad_us[] = { "__x" };
	xtc_metric_family_opts_t fo = XTC_METRIC_FAMILY_OPTS_INIT;
	xtc_metric_family_t *req, *busy, *lat, *bad;
	xtc_counter_t *c200, *c200b, *c500, *cx;
	xtc_gauge_t *g;
	xtc_hist_t *h;
	const char *v200[] = { "200", "GET" }, *v500[] = { "500", "POST" };
	const char *vesc[] = { "a\"b\\c\nd", "\xc3\xa9" };
	const char *vgpu[] = { "gpu0" };
	const char *vnull[] = { "200", NULL };
	const char *vbad8[] = { "\xff\xfe", "GET" };
	const char *vsurr[] = { "\xed\xa0\x80", "GET" };
	const char *vlong[] = { "\xc0\xaf", "GET" };
	xtc_counter_t *cdup;
	char *page = NULL, key[16], longv[400];
	const char *vk[2];
	const char *env;
	FILE *fp;
	int i;
	(void)p;
	(void)d;

	/* Bad opts. */
	fo.kind = XTC_METRIC_HIST;
	fo.name = "x";
	fo.label_names = bad_le;
	fo.n_labels = 1;
	munit_assert_int(xtc_metric_family_create(&fo, &bad), ==, XTC_E_INVAL);
	fo.label_names = bad_dup;
	fo.n_labels = 2;
	munit_assert_int(xtc_metric_family_create(&fo, &bad), ==, XTC_E_INVAL);
	fo.label_names = bad_us;
	fo.n_labels = 1;
	munit_assert_int(xtc_metric_family_create(&fo, &bad), ==, XTC_E_INVAL);
	fo.kind = XTC_METRIC_DIST;
	fo.label_names = dl;
	munit_assert_int(xtc_metric_family_create(&fo, &bad), ==, XTC_E_INVAL);
	fo.kind = XTC_METRIC_COUNTER;
	fo.n_labels = 0;
	munit_assert_int(xtc_metric_family_create(&fo, &bad), ==, XTC_E_INVAL);
	fo.n_labels = 1;
	fo.size = 0;   /* size-first: 0 is refused */
	munit_assert_int(xtc_metric_family_create(&fo, &bad), ==, XTC_E_INVAL);
	fo.size = sizeof fo;
	munit_assert_int(xtc_metric_family_create(NULL, &bad), ==, XTC_E_INVAL);

	/* A counter family, bounded at 5 children. */
	fo.kind = XTC_METRIC_COUNTER;
	fo.name = "davros_requests_total";
	fo.help = "Requests by status.";
	fo.label_names = sl;
	fo.n_labels = 2;
	fo.max_children = 5;
	munit_assert_int(xtc_metric_family_create(&fo, &req), ==, XTC_OK);
	munit_assert_int(xtc_metric_family_counter(req, v200, &c200), ==,
	    XTC_OK);
	munit_assert_int(xtc_metric_family_counter(req, v200, &c200b), ==,
	    XTC_OK);
	munit_assert_ptr_equal(c200, c200b);
	munit_assert_int(xtc_metric_family_counter(req, v500, &c500), ==,
	    XTC_OK);
	munit_assert_int(xtc_metric_family_counter(req, vesc, &cx), ==, XTC_OK);
	munit_assert_int(xtc_metric_family_counter(req, vnull, &cx), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_metric_family_gauge(req, v200, &g), ==,
	    XTC_E_INVAL);
	/* A label value must be UTF-8 (the page must parse). */
	munit_assert_int(xtc_metric_family_counter(req, vbad8, &cx), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_metric_family_counter(req, vsurr, &cx), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_metric_family_counter(req, vlong, &cx), ==,
	    XTC_E_INVAL);
	/* A label list past the lookup's stack buffer, found again. */
	memset(longv, 'x', sizeof longv - 1);
	longv[sizeof longv - 1] = '\0';
	vk[0] = longv;
	vk[1] = "GET";
	munit_assert_int(xtc_metric_family_counter(req, vk, &cx), ==, XTC_OK);
	munit_assert_int(xtc_metric_family_counter(req, vk, &c200b), ==,
	    XTC_OK);
	munit_assert_ptr_equal(cx, c200b);
	/* A name already on the page is refused, family or plain. */
	munit_assert_int(xtc_metric_family_create(&fo, &bad), ==, XTC_E_EXIST);
	munit_assert_int(xtc_counter_create("davros.dup_total", &cdup), ==,
	    XTC_OK);
	fo.name = "davros_dup_total";
	munit_assert_int(xtc_metric_family_create(&fo, &bad), ==, XTC_E_EXIST);
	xtc_counter_destroy(cdup);
	fo.name = "davros_requests_total";
	xtc_counter_add(c200, 7);
	xtc_counter_inc(c500);
	for (i = 0; i < 3; i++) {
		(void)snprintf(key, sizeof key, "%d", 600 + i);
		vk[0] = key;
		vk[1] = "GET";
		cx = NULL;
		munit_assert_int(xtc_metric_family_counter(req, vk, &cx), ==,
		    i == 0 ? XTC_OK : XTC_E_RESOURCE);
		if (i > 0)
			munit_assert_null(cx);
	}
	munit_assert_uint64(xtc_metric_family_refused(req), ==, 2);
	/* An existing tuple still resolves at the bound. */
	munit_assert_int(xtc_metric_family_counter(req, v200, &c200b), ==,
	    XTC_OK);
	munit_assert_ptr_equal(c200, c200b);

	/* A gauge family and a histogram family with fixed bounds. */
	memset(&fo, 0, sizeof fo);
	fo.size = sizeof fo;
	fo.kind = XTC_METRIC_GAUGE;
	fo.name = "davros_device_busy";
	fo.label_names = dl;
	fo.n_labels = 1;
	munit_assert_int(xtc_metric_family_create(&fo, &busy), ==, XTC_OK);
	munit_assert_int(xtc_metric_family_gauge(busy, vgpu, &g), ==, XTC_OK);
	xtc_gauge_set(g, -3);
	fo.kind = XTC_METRIC_HIST;
	fo.name = "davros_latency_seconds";
	fo.help = "Latency.";
	fo.hist_bounds = b3;
	fo.n_hist_bounds = 3;
	munit_assert_int(xtc_metric_family_create(&fo, &lat), ==, XTC_OK);
	munit_assert_int(xtc_metric_family_hist(lat, vgpu, &h), ==, XTC_OK);
	xtc_hist_record_value(h, 0.5);
	xtc_hist_record_value(h, 20.0);

	munit_assert_int(xtc_metrics_write_prometheus(collect_page, &page), >,
	    0);
	if ((env = getenv("XTC_STATS_PAGE")) != NULL &&
	    (fp = fopen(env, "w")) != NULL) {
		(void)fputs(page, fp);
		(void)fclose(fp);
	}
	prom_check(page);
	munit_assert_not_null(strstr(page,
	    "# HELP davros_requests_total Requests by status.\n"
	    "# TYPE davros_requests_total counter\n"
	    "davros_requests_total{status=\"200\",method=\"GET\"} 7\n"
	    "davros_requests_total{status=\"500\",method=\"POST\"} 1\n"
	    "davros_requests_total{status=\"a\\\"b\\\\c\\nd\",method=\"\xc3\xa9\"} 0\n"));
	munit_assert_not_null(strstr(page,
	    "xxx\",method=\"GET\"} 0\n"
	    "davros_requests_total{status=\"600\",method=\"GET\"} 0\n"));
	munit_assert_not_null(strstr(page,
	    "# TYPE davros_device_busy gauge\n"
	    "davros_device_busy{device=\"gpu0\"} -3\n"));
	munit_assert_not_null(strstr(page,
	    "davros_latency_seconds_bucket{device=\"gpu0\",le=\"1.0\"} 1\n"
	    "davros_latency_seconds_bucket{device=\"gpu0\",le=\"10.0\"} 1\n"
	    "davros_latency_seconds_bucket{device=\"gpu0\",le=\"+Inf\"} 2\n"
	    "davros_latency_seconds_sum{device=\"gpu0\"} 20.5\n"
	    "davros_latency_seconds_count{device=\"gpu0\"} 2\n"));
	/* One HELP and one TYPE per family, however many children. */
	munit_assert_null(strstr(strstr(page,
	    "# TYPE davros_requests_total") + 1, "# TYPE davros_requests_total"));
	free(page);

	xtc_metric_family_destroy(req);
	xtc_metric_family_destroy(busy);
	xtc_metric_family_destroy(lat);
	page = NULL;
	munit_assert_int(xtc_metrics_write_prometheus(collect_page, &page), >=,
	    0);
	munit_assert_null(strstr(page, "davros_"));
	free(page);
	xtc_metric_family_destroy(NULL);
	return MUNIT_OK;
}

/* Prometheus dump including a histogram (the XTC_METRIC_HIST arm). */
static MunitResult
test_dump_prometheus_hist(const MunitParameter p[], void *d)
{
	xtc_hist_t *h;
	int pipefd[2];
	char buf[8192] = { 0 };
	ssize_t n;
	int i;
	(void)p; (void)d;
	munit_assert_int(pipe(pipefd), ==, 0);
	munit_assert_int(xtc_hist_create("prom.h", &h), ==, XTC_OK);
	for (i = 1; i <= 100; i++)
		xtc_hist_record(h, i);

	munit_assert_int(xtc_metrics_dump_prometheus(pipefd[1]), >, 0);
	close(pipefd[1]);
	n = read(pipefd[0], buf, sizeof buf - 1);
	munit_assert_size((size_t)n, >, 0);
	/* A real histogram family: cumulative buckets (1..16 are exact
	 * buckets, so le="16" holds 16 values), +Inf, _sum, _count. */
	munit_assert_ptr_not_null(strstr(buf, "# TYPE prom_h histogram\n"));
	munit_assert_ptr_not_null(
	    strstr(buf, "prom_h_bucket{le=\"16.0\"} 16\n"));
	munit_assert_ptr_not_null(
	    strstr(buf, "prom_h_bucket{le=\"+Inf\"} 100\n"));
	munit_assert_ptr_not_null(strstr(buf, "prom_h_sum 5050.0\n"));
	munit_assert_ptr_not_null(strstr(buf, "prom_h_count 100\n"));
	munit_assert_null(strstr(buf, "_p50"));
	prom_check(buf);
	close(pipefd[0]);
	xtc_hist_destroy(h);
	return MUNIT_OK;
}

/* Histogram edge values: small (base < sub-bits), an empty quantile,
 * and a very large value push the bucket-bound math through its arms. */
static MunitResult
test_hist_edges(const MunitParameter p[], void *d)
{
	xtc_hist_t *h;
	int i;
	(void)p; (void)d;
	munit_assert_int(xtc_hist_create("edge.h", &h), ==, XTC_OK);

	/* Empty histogram: quantile is well-defined (0), count is 0. */
	munit_assert_uint64(xtc_hist_count(h), ==, 0);
	munit_assert_int64(xtc_hist_quantile(h, 0.5), >=, 0);
	/* Only zeros: no quantile above the max (0). */
	xtc_hist_record(h, 0);
	munit_assert_int64(xtc_hist_quantile(h, 1.0), ==, 0);
	munit_assert_int64(xtc_hist_max(h), ==, 0);
	xtc_hist_destroy(h);
	munit_assert_int(xtc_hist_create("edge.h", &h), ==, XTC_OK);

	/* Small values (1..8) live in low base buckets -- exercises the
	 * small-base bucket-index and lower-bound arms. */
	for (i = 1; i <= 8; i++)
		xtc_hist_record(h, i);
	/* A negative value is clamped to bucket 0, not a crash. */
	xtc_hist_record(h, -5);
	/* A very large value lands in the top bucket. */
	xtc_hist_record(h, (int64_t)1 << 60);
	munit_assert_uint64(xtc_hist_count(h), ==, 10);

	/* Quantiles across the range are monotonic and in bounds. */
	munit_assert_int64(xtc_hist_quantile(h, 0.0), >=, 0);
	munit_assert_int64(xtc_hist_quantile(h, 0.5), >=, 0);
	munit_assert_int64(xtc_hist_quantile(h, 1.0), >=,
	    xtc_hist_quantile(h, 0.5));
	xtc_hist_destroy(h);
	xtc_hist_destroy(NULL);   /* NULL no-op */
	return MUNIT_OK;
}

/* A latency far above the old 2^24 ns (16.8 ms) top bucket must be
 * reported as itself, not clamped: 99 x 1 ms + 1 x 500 ms, the shape of
 * a checkpoint stall in a stream of fast commits. */
static MunitResult
test_hist_range(const MunitParameter p[], void *d)
{
	xtc_hist_t *h;
	int64_t ms = 1000000, q50, q99, q995, q100;
	int i;
	(void)p; (void)d;
	munit_assert_int(xtc_hist_create("range.h", &h), ==, XTC_OK);
	munit_assert_int64(xtc_hist_max(h), ==, 0);
	for (i = 0; i < 99; i++)
		xtc_hist_record(h, 1 * ms);
	xtc_hist_record(h, 500 * ms);
	q50 = xtc_hist_quantile(h, 0.50);
	q99 = xtc_hist_quantile(h, 0.99);
	q995 = xtc_hist_quantile(h, 0.995);
	q100 = xtc_hist_quantile(h, 1.0);
	/* Quantiles are bucket UPPER bounds (never below the true value),
	 * within one sub-bucket (1/16 of the octave) of it. */
	munit_assert_int64(q50, >=, 1 * ms);
	munit_assert_int64(q50, <=, 1 * ms + ms / 16);
	munit_assert_int64(q99, >=, 1 * ms);
	munit_assert_int64(q99, <=, 1 * ms + ms / 16);
	munit_assert_int64(q995, >=, 500 * ms);
	/* ... and never above the largest value recorded. */
	munit_assert_int64(q995, <=, 500 * ms);
	munit_assert_int64(q100, ==, 500 * ms);
	munit_assert_int64(xtc_hist_max(h), ==, 500 * ms);

	/* A value past the widest bucket is still counted and is the max. */
	xtc_hist_record(h, (int64_t)1 << 60);
	munit_assert_uint64(xtc_hist_count(h), ==, 101);
	munit_assert_int64(xtc_hist_max(h), ==, (int64_t)1 << 60);
	munit_assert_int64(xtc_hist_quantile(h, 1.0), ==, (int64_t)1 << 60);
	munit_assert_int64(xtc_hist_quantile(h, 0.995), >=, 500 * ms);
	munit_assert_int64(xtc_hist_quantile(h, 0.50), <=, 1 * ms + ms / 16);
	xtc_hist_destroy(h);
	munit_assert_int64(xtc_hist_max(NULL), ==, 0);
	return MUNIT_OK;
}

/* Every recorded value v satisfies v <= quantile(rank(v)) <= v + v/8,
 * at every octave the histogram covers (1 ns .. 2^40 ns ~ 18 min). */
static MunitResult
test_hist_upper_bound(const MunitParameter p[], void *d)
{
	xtc_hist_t *h;
	int k;
	int64_t v, q;
	(void)p; (void)d;
	for (k = 0; k < 40; k++) {
		munit_assert_int(xtc_hist_create("ub.h", &h), ==, XTC_OK);
		v = ((int64_t)1 << k) + ((int64_t)1 << k) / 3;
		xtc_hist_record(h, 1);
		xtc_hist_record(h, v);
		xtc_hist_record(h, v * 2);
		q = xtc_hist_quantile(h, 0.5);   /* rank 2 of 3: v */
		munit_assert_int64(q, >=, v);
		munit_assert_int64(q, <=, v + v / 8);
		munit_assert_int64(xtc_hist_quantile(h, 1.0), ==, v * 2);
		xtc_hist_destroy(h);
	}
	return MUNIT_OK;
}

#define N_HIST_THREADS  8
#define N_HIST_REC      50000

static xtc_hist_t *g_concurrent_h;

static void *
hist_worker(void *arg)
{
	int id = (int)(intptr_t)arg;
	int i;
	for (i = 0; i < N_HIST_REC; i++)
		xtc_hist_record(g_concurrent_h, (int64_t)(id * N_HIST_REC + i));
	return NULL;
}

/* The max is exact under concurrent recorders on many shards. */
static MunitResult
test_hist_max_concurrent(const MunitParameter p[], void *d)
{
	pthread_t th[N_HIST_THREADS];
	int i;
	(void)p; (void)d;
	munit_assert_int(xtc_hist_create("test.hc", &g_concurrent_h), ==,
	    XTC_OK);
	for (i = 0; i < N_HIST_THREADS; i++)
		pthread_create(&th[i], NULL, hist_worker, (void *)(intptr_t)i);
	for (i = 0; i < N_HIST_THREADS; i++) pthread_join(th[i], NULL);
	munit_assert_uint64(xtc_hist_count(g_concurrent_h), ==,
	    (uint64_t)N_HIST_THREADS * N_HIST_REC);
	munit_assert_int64(xtc_hist_max(g_concurrent_h), ==,
	    (int64_t)N_HIST_THREADS * N_HIST_REC - 1);
	xtc_hist_destroy(g_concurrent_h);
	return MUNIT_OK;
}

/* A 63-byte metric name (the longest the registry keeps) still dumps
 * every histogram line. */
static MunitResult
test_dump_prometheus_long_name(const MunitParameter p[], void *d)
{
	static const char name[] =
	    "a_metric_name_that_is_exactly_sixty_three_bytes_long_0123456789";
	xtc_hist_t *h;
	xtc_dist_t *dd;
	int pipefd[2];
	char buf[4096] = {0}, want[128];
	size_t got = 0;
	ssize_t n;
	(void)p; (void)d;
	munit_assert_size(sizeof name - 1, ==, 63);
	munit_assert_int(pipe(pipefd), ==, 0);
	munit_assert_int(xtc_hist_create(name, &h), ==, XTC_OK);
	munit_assert_int(xtc_dist_create("long.d", &dd), ==, XTC_OK);
	xtc_hist_record(h, 123456789);
	xtc_dist_record(dd, 1.0);
	munit_assert_int(xtc_metrics_dump_prometheus(pipefd[1]), >, 0);
	close(pipefd[1]);
	while (got < sizeof buf - 1 &&
	    (n = read(pipefd[0], buf + got, sizeof buf - 1 - got)) > 0)
		got += (size_t)n;
	close(pipefd[0]);
	snprintf(want, sizeof want, "%s_sum 123456789.0\n", name);
	munit_assert_ptr_not_null(strstr(buf, want));
	snprintf(want, sizeof want, "%s_count 1\n", name);
	munit_assert_ptr_not_null(strstr(buf, want));
	/* The next metric's lines are intact (no garbage, no NUL), and a
	 * dist is a summary (mean = _sum / _count) plus a _stddev gauge. */
	munit_assert_size(strlen(buf), ==, got);
	munit_assert_ptr_not_null(strstr(buf,
	    "# TYPE long_d summary\n"
	    "long_d_sum 1.0\nlong_d_count 1\n# TYPE long_d_stddev gauge\n"
	    "long_d_stddev 0.0\n"));
	prom_check(buf);
	xtc_hist_destroy(h);
	xtc_dist_destroy(dd);
	return MUNIT_OK;
}

static MunitResult
test_counter_gauge_scale(const MunitParameter p[], void *d)
{
	static const char *const dl[] = { "device" };
	static const double b1[] = { 1.0 };
	xtc_metric_family_opts_t fo = XTC_METRIC_FAMILY_OPTS_INIT;
	xtc_metric_family_t *fam = NULL, *bad = NULL;
	xtc_counter_t *c, *plain, *kid = NULL;
	xtc_gauge_t *g;
	xtc_hist_t *h;
	const char *vgpu[] = { "gpu0" };
	char *page = NULL;
	double nan = NAN;
	(void)p;
	(void)d;

	munit_assert_int(xtc_counter_create("sc.busy_seconds_total", &c), ==,
	    XTC_OK);
	munit_assert_int(xtc_gauge_create("sc.depth_seconds", &g), ==, XTC_OK);
	munit_assert_int(xtc_counter_create("sc.plain_total", &plain), ==,
	    XTC_OK);
	munit_assert_int(xtc_hist_create("sc.lat_seconds", &h), ==, XTC_OK);

	/* Only a registered counter or gauge takes a scale. */
	munit_assert_int(xtc_metrics_set_scale(NULL, 1e-9), ==, XTC_E_INVAL);
	munit_assert_int(xtc_metrics_set_scale(c, 0.0), ==, XTC_E_INVAL);
	munit_assert_int(xtc_metrics_set_scale(c, -1.0), ==, XTC_E_INVAL);
	munit_assert_int(xtc_metrics_set_scale(c, nan), ==, XTC_E_INVAL);
	munit_assert_int(xtc_metrics_set_scale(c, HUGE_VAL), ==, XTC_E_INVAL);
	munit_assert_int(xtc_metrics_set_scale(h, 1e-9), ==, XTC_E_INVAL);
	munit_assert_int(xtc_metrics_set_scale(&page, 1e-9), ==, XTC_E_INVAL);
	/* The band is closed at BOTH ends: a denormal factor renders every
	 * value as 0, which a scrape cannot tell from a dead series, and a
	 * huge one renders a single count as inf. */
	munit_assert_int(xtc_metrics_set_scale(c, 5e-324), ==, XTC_E_INVAL);
	munit_assert_int(xtc_metrics_set_scale(c, 1e-301), ==, XTC_E_INVAL);
	munit_assert_int(xtc_metrics_set_scale(c, 1e308), ==, XTC_E_INVAL);
	munit_assert_int(xtc_metrics_set_scale(c, 1e301), ==, XTC_E_INVAL);
	munit_assert_int(xtc_metrics_set_scale(c, 1e-300), ==, XTC_OK);
	munit_assert_int(xtc_metrics_set_scale(c, 1e300), ==, XTC_OK);
	munit_assert_int(xtc_metrics_set_scale(c, 1e-9), ==, XTC_OK);
	munit_assert_int(xtc_metrics_set_scale(g, 1e-9), ==, XTC_OK);

	/* A counter family's scale reaches every child; a histogram
	 * family refuses it (hist_scale is its field). */
	fo.kind = XTC_METRIC_HIST;
	fo.name = "sc_bad_seconds";
	fo.label_names = dl;
	fo.n_labels = 1;
	fo.hist_bounds = b1;
	fo.n_hist_bounds = 1;
	fo.scale = 1e-9;
	munit_assert_int(xtc_metric_family_create(&fo, &bad), ==, XTC_E_INVAL);
	memset(&fo, 0, sizeof fo);
	fo.size = sizeof fo;
	fo.kind = XTC_METRIC_COUNTER;
	fo.name = "sc_device_busy_seconds_total";
	fo.label_names = dl;
	fo.n_labels = 1;
	fo.scale = -1.0;
	munit_assert_int(xtc_metric_family_create(&fo, &bad), ==, XTC_E_INVAL);
	fo.scale = 5e-324;
	munit_assert_int(xtc_metric_family_create(&fo, &bad), ==, XTC_E_INVAL);
	fo.scale = 1e308;
	munit_assert_int(xtc_metric_family_create(&fo, &bad), ==, XTC_E_INVAL);
	fo.scale = 1e-9;
	munit_assert_int(xtc_metric_family_create(&fo, &fam), ==, XTC_OK);
	munit_assert_int(xtc_metric_family_counter(fam, vgpu, &kid), ==,
	    XTC_OK);

	/* The read keeps the integer; only the exposition scales. */
	xtc_counter_add(c, 1500000000);          /* 1.5 s in ns */
	xtc_gauge_set(g, 1);                     /* 1 ns */
	xtc_counter_add(plain, 1500000000);
	xtc_counter_add(kid, 9007199254740992LL); /* 2^53 ns */
	munit_assert_uint64(xtc_counter_read(c), ==, 1500000000);
	munit_assert_int64(xtc_gauge_read(g), ==, 1);

	munit_assert_int(xtc_metrics_write_prometheus(collect_page, &page), >,
	    0);
	prom_check(page);
	/* 1.5 s, a 1 ns step, and 2^53 ns, each round-tripping. */
	munit_assert_not_null(strstr(page,
	    "# TYPE sc_busy_seconds_total counter\nsc_busy_seconds_total 1.5\n"));
	munit_assert_not_null(strstr(page,
	    "# TYPE sc_depth_seconds gauge\nsc_depth_seconds 1e-09\n"));
	munit_assert_not_null(strstr(page,
	    "# TYPE sc_device_busy_seconds_total counter\n"
	    "sc_device_busy_seconds_total{device=\"gpu0\"} "
	    "9007199.254740993\n"));
	/* An unscaled counter renders the integer it always did. */
	munit_assert_not_null(strstr(page,
	    "# TYPE sc_plain_total counter\nsc_plain_total 1500000000\n"));
	free(page);
	page = NULL;

	/* A second scale replaces the first. */
	munit_assert_int(xtc_metrics_set_scale(c, 1e-6), ==, XTC_OK);
	munit_assert_int(xtc_metrics_write_prometheus(collect_page, &page), >,
	    0);
	munit_assert_not_null(strstr(page, "sc_busy_seconds_total 1500.0\n"));
	free(page);

	xtc_metric_family_destroy(fam);
	xtc_hist_destroy(h);
	xtc_counter_destroy(plain);
	xtc_gauge_destroy(g);
	xtc_counter_destroy(c);
	/* A destroyed metric is gone from the registry: no scale for it. */
	munit_assert_int(xtc_metrics_set_scale(c, 1e-9), ==, XTC_E_INVAL);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/counter_basic",      test_counter_basic,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/runtime_metrics",    test_runtime_metrics,    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/counter_concurrent", test_counter_concurrent, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/gauge_basic",        test_gauge_basic,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/hist_basic",         test_hist_basic,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/dist_basic",         test_dist_basic,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/dist_concurrent",    test_dist_concurrent,    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/iterate",            test_iterate,            NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/dump_prometheus",    test_dump_prometheus,    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/dump_prom_hist",     test_dump_prometheus_hist, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/metric_family",      test_metric_family,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/hist_edges",         test_hist_edges,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/hist_range",         test_hist_range,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/hist_upper_bound",   test_hist_upper_bound,   NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/hist_max_concurrent", test_hist_max_concurrent, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/dump_prom_long_name", test_dump_prometheus_long_name, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/hist_bounds",        test_hist_bounds,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/hist_sum_quantiles_scale", test_hist_sum_quantiles_scale, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/counter_gauge_scale", test_counter_gauge_scale, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = {
	"/m12/stats", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE
};
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
