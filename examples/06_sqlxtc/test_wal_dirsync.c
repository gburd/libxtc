/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * SPDX-License-Identifier: ISC
 *
 * examples/06_sqlxtc/test_wal_dirsync.c
 *	A failed directory fsync after the rename that installs a compacted
 *	log is a failed log write: the rename may be lost to a crash, which
 *	brings the old log back, and every commit appended to the new file
 *	with it.  fsync is interposed: while g_arm is set, an fsync of a
 *	directory fails with EIO; a file syncs for real.
 *	  ckpt    wal_checkpoint returns XTC_E_IO, the log fail-stops and
 *	          refuses the next commit; the crash (the rename undone:
 *	          the old log back under the name) still has every
 *	          acknowledged commit;
 *	  online  wal_ockpt_finish, the online checkpoint's last step, the
 *	          same.
 *	Before the fix both returned XTC_OK and the log took the commits
 *	that the crash then lost.
 *	#includes wal.c (its static wal_sync_dir is the code under test).
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* RTLD_NEXT */
#endif
#include <dlfcn.h>
#include "wal.c"

#include <sys/stat.h>

#include "xtc.h"
#include "t_tmp.h"

#define N    50
#define BODY 100

static int g_arm;           /* 1: an fsync of a directory fails (EIO) */

int
fsync(int fd)
{
	static int (*real)(int);
	struct stat sb;
	void *sym;

	if (real == NULL) {
		sym = dlsym(RTLD_NEXT, "fsync");
		memcpy(&real, &sym, sizeof real);
	}
	if (g_arm && fstat(fd, &sb) == 0 && S_ISDIR(sb.st_mode)) {
		errno = EIO;
		return -1;
	}
	return real(fd);
}

static int
commit(wal_t *w)
{
	char body[BODY];
	uint64_t lsn;

	memset(body, 'q', sizeof body);
	return wal_commit_sync(w, body, sizeof body, &lsn);
}

static int
count_cb(uint64_t lsn, const void *rec, uint32_t len, void *u)
{
	(void)lsn;
	(void)rec;
	(void)len;
	(*(int *)u)++;
	return 0;
}

static int
dump_one(wal_emit_fn emit, void *emit_ctx, void *user)
{
	(void)user;
	emit(emit_ctx, "ckpt", 4);
	return XTC_OK;
}

/* A log at `path` holding N commits, and a hard link `old` to its file:
 * what a crash that loses the compaction's rename brings back. */
static wal_t *
setup(const char *path, const char *old)
{
	wal_opts_t wo;
	wal_t *w = NULL;
	int i;

	memset(&wo, 0, sizeof wo);
	wo.path = path;
	CK(wal_open(&wo, &w) == XTC_OK);
	if (w == NULL)
		return NULL;
	for (i = 0; i < N; i++)
		CK(commit(w) == XTC_OK);
	CK(link(path, old) == 0);
	return w;
}

/* After the fault: no commit is taken, and the crash (the old log back
 * under the name) has all N. */
static void
after(wal_t *w, const char *path, const char *old, const char *what)
{
	int n = 0;

	CK(wal_failed(w) == 1);
	CK(commit(w) != XTC_OK);
	wal_close(w);
	CK(rename(old, path) == 0);
	CK(wal_scan(path, count_cb, &n) == XTC_OK);
	CK(n == N);
	(void)unlink(path);
	printf("  %s: failed and fail-stopped; %d of %d after the crash\n",
	    what, n, N);
}

static void
t_ckpt(const char *dir)
{
	char path[300], old[320];
	wal_t *w;
	int rc;

	snprintf(path, sizeof path, "%s/ckpt.log", dir);
	snprintf(old, sizeof old, "%s/ckpt.old", dir);
	if ((w = setup(path, old)) == NULL)
		return;
	g_arm = 1;
	rc = wal_checkpoint(w, path, dump_one, NULL);
	g_arm = 0;
	CK(rc == XTC_E_IO);
	after(w, path, old, "ckpt");
}

static void
t_online(const char *dir)
{
	char path[300], old[320];
	wal_ock_t *k = NULL;
	wal_emit_fn fn;
	void *ctx;
	wal_t *w;
	int rc;

	snprintf(path, sizeof path, "%s/online.log", dir);
	snprintf(old, sizeof old, "%s/online.old", dir);
	if ((w = setup(path, old)) == NULL)
		return;
	CK(wal_ockpt_begin(w, path, &k) == XTC_OK);
	if (k == NULL)
		return;
	wal_ockpt_emitter(k, &fn, &ctx);
	fn(ctx, "ckpt", 4);
	CK(wal_ockpt_catchup(k, NULL) == XTC_OK);
	g_arm = 1;
	rc = wal_ockpt_finish(k);          /* frees k */
	g_arm = 0;
	CK(rc == XTC_E_IO);
	after(w, path, old, "online");
}

int
main(void)
{
	char dir[256];

	t_tmpl(dir, sizeof dir, "waldirsync");
	if (mkdtemp(dir) == NULL) {
		perror("mkdtemp");
		return 1;
	}
	t_ckpt(dir);
	t_online(dir);
	(void)rmdir(dir);
	if (!g_fail)
		printf("ok test_wal_dirsync\n");
	return g_fail;
}
