/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * docs/_includes/snippets/stats_family.c -- a labelled metric family.
 *
 * Requests counted by HTTP status: one family, one child per status
 * value, rendered as one Prometheus block.  The child is looked up once
 * per status and kept; the bound refuses a status the family has no
 * room for.  The snippet checks the page holds the labelled samples.
 *
 * Compiled AND run by test/docs/test_doc_snippets.sh (a release gate): it
 * must exit 0.
 */

/* !region full */
#include <stdio.h>
#include <string.h>

#include "xtc.h"
#include "xtc_stats.h"

struct page {
	char   text[8192];
	size_t len;
};

static int
to_page(const char *buf, size_t len, void *user)
{
	struct page *pg = user;
	if (len >= sizeof pg->text)
		return -1;
	memcpy(pg->text, buf, len + 1);
	pg->len = len;
	return 0;
}

int
main(void)
{
	static const char *const labels[] = { "status" };
	static struct page pg;
	xtc_metric_family_opts_t fo = XTC_METRIC_FAMILY_OPTS_INIT;
	xtc_metric_family_t *reqs;
	xtc_counter_t *ok, *notfound, *c;
	const char *v200[] = { "200" }, *v404[] = { "404" };
	const char *v500[] = { "500" };

	fo.kind = XTC_METRIC_COUNTER;
	fo.name = "server_requests_total";
	fo.help = "Requests by HTTP status.";
	fo.label_names = labels;
	fo.n_labels = 1;
	fo.max_children = 2;   /* small, to show the bound */
	if (xtc_metric_family_create(&fo, &reqs) != XTC_OK)
		return 1;

	/* Look each child up once and keep it for the hot path. */
	if (xtc_metric_family_counter(reqs, v200, &ok) != XTC_OK ||
	    xtc_metric_family_counter(reqs, v404, &notfound) != XTC_OK)
		return 1;
	xtc_counter_add(ok, 3);
	xtc_counter_inc(notfound);

	/* A third status is past the bound: refused, and counted. */
	if (xtc_metric_family_counter(reqs, v500, &c) != XTC_E_RESOURCE)
		return 1;

	if (xtc_metrics_write_prometheus(to_page, &pg) < 0)
		return 1;
	fputs(pg.text, stdout);
	/* !endregion full */

	if (strstr(pg.text, "# TYPE server_requests_total counter\n"
	        "server_requests_total{status=\"200\"} 3\n"
	        "server_requests_total{status=\"404\"} 1\n") == NULL ||
	    xtc_metric_family_refused(reqs) != 1)
		return 1;
	xtc_metric_family_destroy(reqs);
	return 0;
}
