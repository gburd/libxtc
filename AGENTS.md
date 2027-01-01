# Agent Steering -- xtc

Project-specific rules for AI agents (Claude Code, Kiro CLI, Pi, Maki).

## Never Commit

1. **Core dump files** (`core`, `core.*`, `*.core`, `vgcore.*`).
   These are gitignored but if one slips through, remove it immediately.
   They are large, useless outside the original debug session, and
   pollute git history.

2. **Private keys, certificates, or secrets** -- even test-only ones.
   GitHub's secret scanner rejects pushes containing PEM private keys
   regardless of whether they protect anything real.  Instead:
   - Generate test certs at runtime via `openssl req -x509 ...` in
     test setup functions.
   - Clean them up in test teardown.
   - See `test/m18/test_tls_server.c` for the canonical pattern.

3. **API keys, tokens, passwords, .env files** -- standard rule, no
   exceptions.

4. **Build artifacts.** Compiled binaries, object files, static/shared
   libraries, and language-toolchain build trees (Rust `target/`,
   Cargo `*.rlib`/`*.rmeta`, etc.).  Each example and bench directory
   that produces a binary must carry a `.gitignore` for it.  Vendored
   source (e.g. the SQLite amalgamation) is allowed; compiled output
   never is.

   GENERATED-BUT-COMMITTED SOURCE -- allowed, but ONLY these two, and
   they are the complete list as of 2026-07 (do not add more without a
   note here):
     - `dist/configure` -- the autotools-generated configure script,
       committed so a consumer/packager can build WITHOUT autoconf
       installed (the tarball convention; `test/dist/test_install_headers.sh`
       and the macOS no-autoconf path rely on it).
     - `examples/06_sqlxtc/sql_parse_gen.c` -- the Lemon/Lime-generated
       SQL parser, committed like SQLite commits its lemon output
       (regenerating needs the Lime submodule built; the sqlxtc
       Makefile documents it as "the committed generated file").  Since
       2026-11 it is committed in the libxtc-examples repository (the
       `examples/` submodule), not in libxtc.
   These are generated SOURCE, not compiled OUTPUT -- the line the rule
   above draws.  Anything else generated (a `.o`, a lib, a second
   generated `.c`) is an artifact and must be gitignored, not committed.

5. **Internal design/status memos.**  Agent working notes -- design
   explorations, milestone claim logs, status/readiness reviews,
   host-bring-up scratch, per-feature investigation write-ups -- are
   NOT shipped documentation.  They live in `.agent/` (gitignored),
   never in `docs/` or anywhere else in Git.  `docs/` holds ONLY
   consumer-facing documentation: the ones an API user or packager
   reads (API.md, ARCHITECTURE.md, KNOWN_ISSUES.md, abi-stability.md,
   getting-started.md, guide/, locks.md, index.md, PUBLISHING.md, the
   ADRs, Doxyfile) plus reference matrices a shipped man page / README
   legitimately cites (libc-matrix.md, tls.md, tls-matrix.md,
   windows-matrix.md; renamed from `M_*.md` in 2026-11).  A NEW file
   named `M_*.md` is the tell of an agent memo: it belongs in `.agent/`.
   PLAN.md at the root is the historical design rationale that the
   README, man pages and source comments cite; it ships, and is not an
   agent memo.  When moving one out of `docs/`,
   fix or drop every shipped reference to it (README, man pages, source
   header comments, index.md) rather than leaving a dead link.

   `.agent/` is gitignored (`.gitignore`).  NEVER `git add -f`
   a file under `.agent/` -- the `-f` overrides the ignore and is
   exactly how six memos leaked into Git in 2026-07 (removed in
   `4969eda`).  Agent tracking notes stay local-only, full stop; if a
   note's content deserves to ship, it becomes consumer-facing docs
   under `docs/` on its own merits, not a force-added `.agent/` file.

## The examples submodule

`examples/` is the libxtc-examples repository
(codeberg.org/gregburd/libxtc-examples), carried as a git submodule.
Clone with `--recurse-submodules`, or run `git submodule update --init
--recursive`.  Without it libxtc still builds and `make check` /
`make check-dst` / `scripts/dst-corpus.sh` pass, SKIPPING by name the
tests that compile example sources; the release gates that need the
sqlxtc engine (`dst-bug-inject.sh`, `uring-gate.sh`) refuse instead.

- A change to an example is a commit in libxtc-examples, then a libxtc
  commit that moves the submodule pointer.  Push libxtc-examples FIRST:
  a libxtc commit must never point at an examples commit the remote
  does not have.
- The libxtc DST tier links `06_sqlxtc` as its durability client, so
  the pointer is the exact examples commit the tier was tested with.
- Release tarballs are `git archive` of libxtc and contain an empty
  `examples/`; that is intended (the library is what ships).

## Where agent files go: `.agent/` vs `/scratch/libxtc/`

Two places, never confused:

- **`.agent/` (in the repo, gitignored): anything that informs or directs
  an agent working on this code.**  Design notes, plans, briefs,
  reviews and review findings, qualification records, investigation
  write-ups, the scripts and probe sources an investigation used, small
  result tables (csv/md/txt), and the per-campaign kits (`.agent/pNNN/`).
  These STAY in `.agent/`.  Never move them to `/scratch`, `/tmp` or
  `/home`: the next agent must find them next to the code.  A review
  round writes its briefs, FINDINGS.md and plan straight into
  `.agent/<round>/` (e.g. `.agent/review-2026-11/`).
- **`/scratch/libxtc/` (outside the repo): artifacts and cruft.**  Git
  worktrees, build trees (`build_*`, configure output, `autom4te.cache`),
  binaries and objects, release-tarball and repo copies, vendored source
  copies, git bundles, cores, raw per-run logs (`*.log`, `*.err`,
  `*.out`, `*.thr`), archives of host results (`*.tgz`), flame-graph
  SVGs, anything over ~1 MiB.  `/scratch/libxtc/cruft/` holds what was
  swept out of the tree.  Nothing here directs an agent; if a number in
  a raw log matters, copy it into the `.agent/` report that cites it.
- **Never `/tmp` for agent work.**  `/tmp` is on the small root
  filesystem; it filled to 100% during a 2026-11 review run and
  silently truncated reviewer files.  Use `/scratch/libxtc/` for
  throwaway probes and builds, `.agent/` for the notes.
- **The repository root stays clean.**  No stray logs, build trees,
  clones of other projects, or editor/tool leftovers (`*~`) in the
  working tree; `git status --ignored` at the top should show only
  `.agent/`, the editor/agent config dot-files, and the examples' own
  ignored build outputs.
- **This tree is synced to other hosts (unison).**  A file deleted or
  moved here may be copied back from a peer with a newer copy.  After
  moving anything out of the tree, re-check it a few minutes later and
  remove what came back; do not move `.agent/` notes at all.

## Worktrees

- **Git worktrees live in `/scratch/libxtc/<worktree>`**, never inside the
  repository or elsewhere under the home directory.  Remove a worktree as
  soon as its branch is merged or abandoned (`git worktree list` should not
  grow without bound).  This repo has a submodule (`examples/`, the
  libxtc-examples repository, which nests `06_sqlxtc/lime`), so
  `git worktree remove` refuses an
  initialized worktree: confirm `git status` is clean, then
  `git worktree remove --force --force`.  `git worktree move` cannot move
  such a worktree at all: remove it and `git worktree add` it at the new
  path.
- **`.agent/` holds notes, not build output** (see above).  A git bundle
  of history taken before a rewrite still contains what the rewrite
  removed: keep it in `/scratch/libxtc/`, and delete it once the rewrite
  is confirmed on the remote.

## Recovering from a bad commit (history rewrite)

If a core dump, build artifact, or secret reaches the remote, it must
be purged from history -- GitHub's push rules and secret scanner will
reject or flag the repository, and a plain `git rm` only removes it
from the tip, not from history.

Procedure (used 2026-05 to purge `test/m99/core.*`, an 11 MB Rust
`tokio/target/` tree, and a stale `sqlite.zip`):

1. **Back up first.**  `git bundle create /tmp/xtc-backup-$(date
   +%Y%m%d-%H%M%S).bundle --all`.  Keep it until the rewrite is
   confirmed good on the remote.

2. **List what you are purging** so the action is auditable:
   `git rev-list --all --objects | grep -E '<pattern>'`.

3. **Rewrite with git-filter-repo** (available via
   `nix-shell -p git-filter-repo`).  Put the paths in a file and run
   `git filter-repo --force --invert-paths --paths-from-file FILE`.
   Globs use the `glob:` prefix, e.g.
   `glob:bench/conformance/*/tokio/target/**`.

4. **Re-add the remote.**  filter-repo removes `origin` by design;
   `git remote add origin ssh://git@codeberg.org/gregburd/libxtc.git`.

5. **Verify** the blobs are gone from *all* history
   (`git rev-list --all --objects | grep -E '<pattern>'` returns
   nothing) and that the working tree still has every source file.

6. **Force-push requires explicit human approval.**  The agent
   harness blocks `git push --force` and even `--force-with-lease`.
   This is intentional.  A human runs the final push after
   confirming the local rewrite:

   ```sh
   git push --force-with-lease=main:<old-remote-sha> origin main
   ```

   where `<old-remote-sha>` is the remote tip before the rewrite, so
   the push refuses if anyone else pushed in the interim.  Any tags
   that pointed at rewritten commits must be re-pushed too.


## TLS Test Pattern

When writing tests that need certificates:

```c
static int
generate_cert(const char *cert_path, const char *key_path, const char *cn)
{
    char cmd[512];
    snprintf(cmd, sizeof(cmd),
             "openssl req -x509 -newkey rsa:2048 -nodes -days 1 "
             "-keyout %s -out %s -subj /CN=%s 2>/dev/null",
             key_path, cert_path, cn);
    return system(cmd);
}
```

Call in `suite_setup`, `unlink()` in `suite_teardown`.

## Build & Test

```sh
cd build_unix && make -j$(nproc) && make check
```

## DST is the point -- measure it by the RIGHT yardsticks

libxtc's north star is to be as trustworthy as FoundationDB and
TigerBeetle: DST-first, 100% deterministic simulation.  Do NOT judge
that by code-coverage percentage.  Coverage is a hygiene FLOOR for the
DST-reachable code, not the goal, and it undercounts on purpose (the
thread pool, cross-process mmap, native AIO backends, and real TLS wire
are deliberately NOT DST-reachable and are covered by other test tiers
-- m9 threads, m11 shm, m4 native AIO, m18 TLS).  The real yardsticks,
in priority order:

1. DETERMINISM: 100%, ENFORCED (binary, not a percent).  Same seed +
   same config => byte-identical execution, every time.  Enforced by
   the determinism guard (__xtc_sim_nondeterminism traps any
   sim-reachable real clock / env read / raw thread id)
   plus xtc_sim_exec_run refusing XTC_OK if a run hit one -- so every
   sim test proves its own determinism.  Any new sim-reachable
   nondeterministic primitive MUST call the guard.  Never regress this.

   The guard is hooked at exactly these primitives (test/sim/
   test_sim_determinism_guard.c asserts each one still fires, so this
   list cannot silently rot):
     - real/monotonic clock  -- src/os/os_time.c (__os_clock_mono's
       and __os_clock_mono_coarse's non-virtualized fallbacks, and
       __os_clock_real on BOTH the POSIX
       and Windows branches; the WALL clock is never virtualized)
     - host clock            -- src/os/os_time.c (__os_clock_host, on
       the simulator's own thread only, POSIX and Windows).  It is the
       clock of threads outside the seed (a device thread's
       xtc_thrd_wait, an xtc_par pool thread's poll, an own spin
       budget), so another thread's read does not trip, and the test
       asserts that too; xtc_thrd_wait refuses the simulator's thread
       before reading it.
     - environment read      -- src/os/os_env.c (__os_env_get)
     - raw OS thread id      -- src/os/os_thread.c (__os_thread_self)

   The RNG is not on the list: it is VIRTUALIZED instead (2.0).  An
   un-seeded __os_rand_u64 / xtc_rand_u64 draw under the simulator
   takes the run's XTC_SIM_RNG_RAND stream (src/os/os_rand.c), so it
   replays; the guard test asserts it does not trip and does replay.
   A draw with the virtual clock on but OUTSIDE a run (a harness's
   setup between xtc_sim_clock_enable and xtc_sim_exec_run) is not a
   run draw: the thread auto-seeds, from the virtual time XOR a
   constant, never its TLS address (since 2.3; before, the address
   carried the ASLR layout into the draws, so a DST harness's CREATE
   INDEX key, and the tree it shaped, differed between processes).
   The guard test asserts two concurrent threads draw the same value
   there.  Off the virtual clock the address stays in the seed, so
   real threads still get distinct streams.

   The CPU topology is not on the list either: it is VIRTUALIZED (2.4).
   Under the simulator xtc_topology returns a fixed synthetic 8-CPU host
   and xtc_thread_set_cpus checks against it and pins nothing
   (src/os/os_topo.c); the guard test asserts both, untrapped.

   CONSUMER-VISIBLE COROLLARY: xtc_clock_mono is virtualized by the
   simulator and is the clock to use on any sim-reachable path;
   xtc_clock_real is NOT virtualized.  A value DERIVED from real time
   before a sim run must not reach the run either -- and the guard
   cannot see that class, because the real read happened outside the
   run.  The 1.60 version of hlc_phys_ms (examples/06_sqlxtc/xstore.c)
   was exactly that: xtc_clock_mono plus a wall-clock offset sampled
   once, off the simulator, so every commit stamp of a run carried the
   real time of the warm-up, and two runs of one seed minted different
   stamps (about 5% of test_sim_sqlxtc_ckpt replays failed once the
   B-tree's separators depended on the stamp bytes).  The rule: under
   the virtual clock (xtc_sim_clock_is_active()) a wall-clock-like value
   is the virtual time plus a FIXED constant, never an offset sampled
   from real time; off the simulator it may anchor to the wall clock.
   hlc_phys_ms and vxf_now_ms ('now') now do that, and the state a run
   starts from must be a function of the seed too (a commit clock left
   by an earlier run or an off-sim commit carries its time forward:
   reset it, xstore_clock_reset, or make every commit of the seed run
   under the virtual clock).  The sqlxtc DST tiers hash every commit
   stamp into their replay check, and `test_sim_sqlxtc_ckpt 1 6 sleep`
   lets real time pass between the runs, so a leak fails every time.

2. VOLUME SURVIVED: seeds x fault-classes run with ZERO invariant
   violation.  This is the trust-building number and it grows over
   time -- the swarm/soak sweeps report it; run them at scale nightly.
   "N seeds across M fault classes, no durability/safety violation" is
   the honest confidence statement, not a coverage figure.

3. FAULT-SPACE COVERAGE: which faults / buggify sites the sweep
   actually ACTIVATED (not which lines executed).  The question is
   "did we inject a partition WHILE a commit was in flight WHILE the
   disk was slow," not "did we run this line."  xtc_sim_buggify_site /
   _reached_count expose it; the swarm reports it; a sweep that does
   not hit enough is a gap to fix.

4. BUG-DETECTION LATENCY (the killer metric): plant a KNOWN
   durability/safety bug behind a compile flag and prove DST catches
   it within K seeds, deterministically, with a replayable trace.
   "If you break it, the simulator finds it fast and hands you the
   exact seed" is what lets us truthfully claim FDB/TigerBeetle-grade
   testing.  See src/inc/xtc_dst_inject.h (the planted bugs) and
   scripts/dst-bug-inject.sh (which test must catch each, and how).
   When you add a new safety invariant, add a planted-bug case that DST
   must catch.

5. PIN EVERY FAILING SEED.  A seed that failed once is a REPRODUCER,
   and it is the only thing that proves the fix still holds next year.
   Random sweeps roll fresh seeds nightly, so an unrecorded failing
   seed is GONE.  When any sweep fails, add a row to
   test/sim/corpus/seeds.txt: <test> <seed> <count> <description>, with
   the FIXING COMMIT in the description.  scripts/dst-corpus.sh re-runs
   the whole corpus on every push and fails if a pinned seed regresses.
   The swarm prints a paste-ready row on failure -- use it.

   Verify a pin BOTH ways before trusting it: the offset must reproduce
   the named seed AND FAIL on the pre-fix build.  A pinned row that
   passes without the fix is decoration, not a guard.  (The swarm's
   reported seed is DERIVED, 0x9E3779B97F4A7C15 * (base+s+1), not an
   argv the test takes, so the pin is the base OFFSET.)

   Pinned seeds and volume sweeps are COMPLEMENTARY, not substitutes:
   the corpus proves old bugs stay fixed, fresh seeds find new ones.
   Never delete a corpus row to make a sweep green.

Line coverage of the DST-REACHABLE public-API code is still a useful
floor (catches "this whole branch is never exercised"); measure and
track it, but state the claim precisely as ">85% of the DST-reachable
public surface," and never force thread-only / real-kernel / native-
backend code to a coverage number UNDER DST -- that is dishonest.

The surface is defined mechanically, not by a hand-kept list:
scripts/dst_surface.py computes it on every `scripts/coverage.sh` run
from gcc's call-graph and CFG dumps of the sim build, and
coverage_summary.py prints the figure next to the totals with the rule.
The rule, in short: the sim build's exported functions (dist/libxtc.map)
and everything they call, take the address of, or hold in a static
table, with the native io and real TLS backends compiled out
(--with-io-backend=sim --with-tls=none), the not-simulating side of
every `__xtc_sim_active()` test cut, and thread bodies (anything handed
to a thread-creating call) cut.  So the thread pool, the exec workers,
the real fork/exec path, the aio offload and the native backends drop
out because the code says so, and a new gate or thread moves the
boundary by itself.  It is reported twice: covered by any tier (the
claim) and by the DST tier alone (how much of it the simulator itself
exercises).  Known residue the rules keep IN (in-process code that
needs a real kernel object, so a lower figure, never a higher one): the
slab's shared-memory mode, the xproc parent path past xtc_osproc_spawn's
NOSYS under the simulator, and pool code reached without a sim gate
(xtc_blocking_submit); about 450 of the surface's ~20,000 lines.  Never
cut code by hand to raise the number; if something belongs outside,
gate it on the simulator in the code.

## Continuous integration -- always check after pushing

The repository lives on Codeberg (`origin`,
`ssh://git@codeberg.org/gregburd/libxtc.git`) and is mirrored to
GitHub (`gburd/libxtc`), where the Actions CI runs (.github/workflows/
ci.yml, on pushes to `main`, `lts/2.9` and `lts/2.1` and on pull requests): gcc
and clang `make check`, AddressSanitizer and UndefinedBehaviorSanitizer
over `make check` and over a core DST subset, ThreadSanitizer, Valgrind, musl
(x86-64 and aarch64), the DST tier with bug injection and the seed
corpus, the hegel property tier, the five TLS backends, the examples,
macOS, FreeBSD, riscv64, and an MSVC build that runs a smoke test and a
munit subset.

**After every push -- and without exception after pushing a tagged
release -- verify CI went green.**  CI can fail on something the
local `make check` does not catch (a sanitizer not enabled locally,
a different compiler, a backend the local build did not select).  A
red pipeline that nobody looks at silently rots: this project once
accumulated dozens of consecutive failing runs from one latent UBSan
misalignment because pushes were not being checked.

**GitHub Actions is the only CI.**  Codeberg disabled hosted Forgejo
Actions for this repository on 2026-10-30 (its issue #1: too many
pipelines).  Do not re-enable it, dispatch `.forgejo/` workflows, or
move CI to another hosted runner without the maintainer's decision.
Each push to `main` runs the whole matrix, so batch fixes into few
pushes: one push per patch release, not one per fix.

**Branches.**  `main` takes everything first.  The LTS lines are
`lts/2.9` (2.9.x, cut 2026-12-14) and `lts/2.1` (2.1.x, supported to
2029-10-29), SemVer: bug fixes only, cherry-picked from `main` after
they land there, to each line a fix applies to.  The newest 2.9.x is
"Latest" on both forges; a 2.1.x released beside it is not.
New features, API changes and new error codes stay on `main` and ship
in development releases, named by date (vYYYY.MM.DD[.N]) and published
as pre-releases with source artefacts only (no .deb/.rpm).  v2.2.0 was
the last SemVer release from `main` before v2.9.0, which starts the
2.9 LTS line (docs/PUBLISHING.md, "Cutting a new LTS line").  A
development release keeps two
versions: dist/version.in holds the ABI level (3.0.0 on main since
2.9.0: the XTC_VERSION_MAJOR/_MINOR/_PATCH macros, the SONAME
libxtc.so.MAJOR, the symbol nodes XTC_MAJOR.N), and dist/release.in, committed only on the
release commit, holds the date name (XTC_VERSION_STRING, pkg-config's
Version, the tag); dist/release_name.sh is the rule every reader
uses.  The procedures for both kinds are in docs/PUBLISHING.md.

```sh
# wait for the mirror to sync (~30-60s), then:
gh run list --repo gburd/libxtc --limit 5
# inspect a failure:
gh run view <run-id> --repo gburd/libxtc --log-failed | \
    grep -iE 'runtime error|FAIL|error:|Assertion'
```

Fix CI failures promptly and treat them as first-class -- the README
claims the library is CI-tested under sanitizers, so the badge must
be true.  The local sanitizer build that mirrors CI most closely:

```sh
B=$(mktemp -d)
( cd "$B" && CFLAGS='-fsanitize=undefined -fno-omit-frame-pointer -g -O1' \
    LDFLAGS='-fsanitize=undefined' /path/to/dist/configure --with-tls=auto && \
    UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 make check )
```

## Cutting a release -- what green does NOT cover

`make check` passing is NOT a qualified release.  Three tiers are
invisible to it, and each has shipped a real defect through a fully
green run:

1. **`make check-dst` needs its own build** (`--with-io-backend=sim`),
   so a sim-only regression hides behind a green native run.  v1.49.2
   did exactly this: a cyclic slab free list that hung
   `xtc_slab_destroy` forever was invisible to `make check` on both
   epoll and io_uring, and only `test_sim_lockmgr` caught it.  RUN
   `make check-dst`.

2. **A TAG DOES NOT RUN THE NIGHTLY TIERS.**  `ci.yml`'s push filter is
   `branches: [main, lts/2.9, lts/2.1]`; a tag runs ci.yml only through
   release.yml's `workflow_call`, and the 100k-seed swarm and CBMC gate
   on `schedule`/`workflow_dispatch`, so on a tag those jobs SKIP -- and
   a skip does not fail the pipeline.  RUN THE 100k
   SWARM BY HAND at release time:

   ```sh
   # 4 disjoint shards x 25k, the split CI uses, from a base of today's
   b=$(( $(date +%s) / 86400 * 100000 ))
   for base in $b $((b+25000)) $((b+50000)) $((b+75000)); do
       ./build_sim/test_sim_swarm 25000 "$base" > "swarm-$base.log" 2>&1 &
   done; wait; grep -l FAIL swarm-*.log
   ```

   At v1.49.2 this found 3 failing seeds on a freshly-armed oracle that
   nothing else would have surfaced before publication.  Pin whatever it
   finds (see the corpus rule in the DST yardsticks above).

3. **MULTIPLE BACKENDS, not just the default.**  Run at least one
   readiness backend AND one completion backend.  When no BSD/Windows
   host is available, `poll` and `select` are the best available proxy
   for kqueue: they keep a USERSPACE fd registry, which is where the
   historical kqueue multi-registration bug lived, so they exercise that
   hazard class for anything touching fd-registration or cancellation
   cleanup.  They are NOT a substitute for a real kqueue/IOCP run --
   state plainly which platforms were not tested.

State the qualification precisely and name what was NOT run.  "Green"
without the tier list is how a release claims more than it tested.

4. **PERFORMANCE, against the previous release.**  `make check` cannot
   see a slowdown.  Run `scripts/perf-gate.sh vPREV HEAD OUTDIR` on one
   dedicated, measurement-grade host (deep CPU idle states off: the
   script refuses otherwise).  It builds both releases and A/Bs 19 hot
   path cells; a cell fails when its median is worse by more than its
   threshold AND the ranges do not overlap.  A regression that ships on
   purpose is passed by name (`PERF_GATE_ACCEPT=cell`) and named in the
   release notes.  See bench/PERF_GATE.md.  Never accept an agent's
   speedup measured on one host without re-running the cell on the
   gate host: a +70% on 16 vCPUs was -45% on 64 in 1.59.

5. **io_uring use**, with `scripts/uring-gate.sh` (below).

## io_uring use is a release gate (uringscope)

libxtc's Linux performance rests on io_uring, and io_uring fails quietly:
a request that falls off the fast path onto an io-wq worker thread, a
CQ that overflows, a request that never completes, or two in-flight
requests on one buffer all return success.  `strace` cannot see inside
the rings.  uringscope (in the nix dev shell; github.com/rch0wdhury/
uringscope) traces the kernel's io_uring tracepoints and names these.

- **During development**, run the test or example you are changing
  under it whenever the change touches src/io/, src/ptc/aio.c, the
  loop's poll path, sqlxtc's WAL or page I/O, or an example's socket
  handling:

  ```sh
  sudo uringscope -f --json=r.json -- ./test_x
  jq -r '.findings[] | "\(.severity) \(.tag): \(.message)"' r.json
  ```

  Use `-f` (libxtc runs one ring per loop thread), an absolute path
  (sudo's PATH drops `.`), and a run long enough to observe:
  uringscope polls every 100 ms and a test that ends sooner reports
  NODATA, which is not a pass.  `--check` adds buffer-hazard detection
  (overlapping in-flight buffers, registered-buffer lifetime, unmap
  while in flight); run it over the io tests the way you would ASan.

- **As a release gate**, `sudo scripts/uring-gate.sh BUILD_DIR OUTDIR`
  (CHECK=1 for the hazard pass) runs the aio, exec, WAL, crash-oracle
  and rexis workloads.  A WARN/CRIT finding fails it unless the
  workload's row in the script lists the tag as understood (and says
  why, with a control measured on plain liburing).  NODATA fails a
  workload that should use io_uring.  INFO findings never fail; BATCH
  (SQEs per io_uring_enter) is reported so a release can show it
  moving.  Quote its table in the release qualification.

- **Adding an allowance is a decision, not a fix.**  Before allowing a
  PUNT, reproduce it with plain liburing (no libxtc) on the same kernel
  and filesystem; if liburing does not punt, libxtc is doing something
  wrong.  The current allowances (FSYNC, buffered writes contending on
  one inode from many rings, page-file extension) were each measured
  that way.

## Allocation alignment

Any struct with an over-aligned member (`_Alignas(XTC_CACHE_LINE)`,
stricter than `max_align_t`) MUST be heap-allocated with
`__os_aligned_alloc` and released with `__os_aligned_free` -- never
`__os_calloc`/`__os_free`, which only guarantee `max_align_t` and
trip UBSan's alignment check (and can fault on stricter targets or
corrupt the heap on Windows).  This applies to the struct itself and
to arrays whose element type is over-aligned (the array base must be
aligned or element 0 is misaligned).  `aligned()` and `aligned_free()`
are a matched pair in the allocator vtable.

## API discipline (merge gate: test/dist/test_api_discipline.sh, in make check + CI)

Five rules, enforced by the gates (rule 5 by its own).  A rare, justified exception on a
single line carries a `/* XTC_RAW_OK: reason */` (or the existing
`XTC_BLOCKING_OK`) marker.

1. LIBRARY code uses the `__os_*` wrappers, never the raw wrapped
   primitives (malloc/calloc/realloc/free/strdup, pthread_create,
   clock_gettime/gettimeofday/nanosleep/usleep, getenv).  The wrappers add the
   allocator hook (embedder accounting), the async-signal-unsafe
   bracket, and portability; raw calls bypass all three (and a raw
   malloc handed to a caller who frees it with xtc_free/__os_free is a
   mismatched free / heap corruption under a custom allocator).  The
   ONLY place the raw primitive is allowed is inside the wrapper's own
   implementation (src/os/*) or a marked platform shim.

2. Never `(void)__os_malloc(...)` (or _calloc/_realloc); always check
   `!= XTC_OK`.  And do NOT double-check the rc AND the pointer
   `== NULL`: `__os_malloc/_calloc/_realloc` guarantee a NON-NULL
   pointer on XTC_OK (even for size 0), so the NULL half is dead code.

3. CONSUMERS use only the public `xtc_*` API, never the internal
   `__os_*` / `__xtc_*` surface.  The examples are the consumer
   exemplar and must stay clean -- if a consumer needs a primitive, add
   the public `xtc_*` for it (this is why xtc_malloc/_calloc/_realloc/
   _aligned_alloc/_aligned_free, xtc_clock_mono/_real, xtc_thrd_sleep_ns,
   xtc_atomic_i64_load/_add exist).  Inside a fiber use xtc_proc_sleep,
   not xtc_thrd_sleep_ns (which blocks the OS thread).

4. No NAKED block-scoped variables: a bare `{ ... }` introduced only to
   scope a variable is forbidden.  Block-scoped declarations are fine in
   if/while/for/do/switch bodies; otherwise declare at the nearest real
   enclosing block (usually the function top).

5. LIBRARY MESSAGES state their admission (gate:
   test/dist/test_send_admission.sh, in make check + CI).  A message
   the library sends into a mailbox is one of two kinds, chosen by
   what it is, never by habit at the call site:
   - CONTROL: a message the library originates for a receiver that must
     get it (DOWN, link EXIT, ROOM, start ack, svr/fsm/sup replies, the
     drain request, stop kicks, the reaper's enrolment).  Send it with
     `__xtc_send_control` (src/inc/proc_int.h).  It passes mailbox_cap,
     the spurious-full buggify and the sim partition, so the cap no
     longer bounds it: an `/* XTC_CONTROL_BOUND: ... */` comment on the
     statement states the protocol's bound (one per call in flight, one
     per link or monitor, one per stop), and a discarded result is
     `(void)`.
   - USER: the caller's own traffic that the library carries (the
     svr/fsm call and cast requests, add_child's request, the pg
     broadcast, the xproc relays) or a hint that something else backs
     (a flag plus a poll).  It is refused at the cap like the
     application's own send.  Mark it `/* XTC_USER_SEND_OK: why */` and
     check the result (a refusal is the caller's XTC_E_AGAIN, or the
     comment says why it is harmless).
   Separately, every library send names what the message IS (XTC_MK_*,
   src/inc/proc_int.h), and the envelope carries that.  A library
   receiver decides by the kind, never by the payload: any sender
   chooses the payload's bytes, a hostile xproc child included (the
   drain request, XTC_APP_SHUTDOWN_MSG, is public and stays by bytes).
   XTC_MK_SYS is the one kind with public meaning (XTC_MSG_SYS): a DOWN,
   link EXIT, ROOM, start ack, or xproc incarnation notice.
   Davros reports 41 and the 2026-12 audit found must-deliver messages
   sent USER by hand (lost replies, a drain that never reached a full
   child); the gate makes that choice visible at every send.

Before cutting a release, run the gates (they are in make check, and CI
runs them); they must print `[api] OK` and `[send-admission] OK`.

## Every export has a use case (gate: test/dist/test_example_reach.sh, in make check + CI)

Every exported function, and every one added later, is used by a
program a user would run or read: a non-test, non-bench source under
examples/, or a doc snippet that make check compiles and runs.  A use
case is a call the program needs, explained in its README or comments,
not a line that calls the function once to satisfy the gate.  A new
export lands with its use in the same series (an examples commit and
the libxtc pointer move), or with one allowlist line in
test/dist/example_reach_allow.txt of one of the two kinds it allows:
`<glob> dst <reason>` (xtc_sim_* and xtc_inject_*, reached from an
example's own DST or injection program) and `<name> deprecated
<replacement>` (the replacement named by its XTC_DEPRECATED).  No other
kind exists; a stale line fails the gate.

scripts/example_reach.py is the census (`--list` names the gaps).  The
gate fails on any gap by default; `XTC_EXAMPLE_REACH=report` makes it
print the count and pass, for a local run in the middle of a series.
Without the examples submodule it skips.

## API conventions (rules 6-14; [GATE] = checked in make check, [REVIEW] = checked in review)

These apply to every NEW public name; the rules marked [GATE] are
checked by test/dist/test_context_tags.sh (every declaration) and
test/dist/test_api_conventions.sh (every name in a map node from
XTC_2.8 on, and every opts struct and callback typedef).  Old names
are brought in line by renaming them: a new symbol, the old one
XTC_DEPRECATED with a bridge in src/xtc_deprecated.c and a row in
docs/deprecations.md, removed no earlier than the next major
(docs/abi-stability.md, Deprecation).  A rare, justified exception
carries `/* XTC_API_OK: reason */` on the declaration.  (The checks
inside test_api_discipline.sh labelled RULE 5 and RULE 6, spawn-then-
link and one atomics layer, are that gate's own numbering, not these.)

6. NAMES
   N1 [REVIEW] A function is xtc_<handle>_<verb>[_<object>]; <handle> is
      the type of its first argument minus xtc_ and _t.  Three closed
      sets are exceptions, and adding to one needs a line here:
      the ambient process (xtc_self, xtc_send[_owned|_wait],
      xtc_recv[_match|_match_info|_correlate], xtc_link, xtc_unlink,
      xtc_monitor, xtc_demonitor, xtc_exit_self, xtc_exit_pid[_timeout],
      xtc_yield)
      and the calling OS thread (xtc_thread_set_cpus, _set_qos,
      _set_sched, xtc_thrd_wait);
      the base (alloc, clocks, sleep, strerror, err_*, version, strl*,
      rand, env, ncpus, cpu_quota, numa, mem, topology); the
      process-global facilities (xtc_runtime_*, xtc_rcu_*, xtc_tail_*,
      xtc_trace_*, xtc_blocking_*, xtc_inspect_*, xtc_dump,
      xtc_metrics_*, xtc_sim_*, xtc_inject_*).
   N2 [REVIEW] One spelling per noun (session, never ssn).  The header
      that declares a handle is named for its prefix.
   N3 [GATE] Callback types are typedefs that end in _fn; a parameter is
      never an inline `int (*)(void *)`.  The cookie is `void *user` (or
      `ud`): the last argument of the callback, and the argument right
      after the callback in the registering call.  Every parameter of a
      declaration is named.
   N4 [REVIEW] Enums are `typedef enum xtc_x { XTC_X_A, ... } xtc_x_t;`,
      and every constant starts with the type's prefix.
   N5 [REVIEW] Closed verb vocabulary: count (elements) / size (bytes);
      stat (fills a size-first struct) / info (one entity); try_<verb>
      (never waits); del (remove an entry); is_/has_ (booleans);
      get_/set_ (accessors); _timeout (takes a relative timeout_ns) /
      _deadline (takes an absolute deadline_ns).  No suffix outside it:
      not _ex, _d, _mt or _opts for a variant.  2.9 renamed the rcu
      domain `_d` calls (xtc_rcu_domain_*), the batch `_mt` calls
      (xtc_batch_post*), xtc_down_decode_ex (xtc_down_info) and
      xtc_runtime_tuning_check_ex (xtc_runtime_tuning_visit), with
      deprecated bridges that 3.0 removed.  3.0 folded five more into
      their base calls (xtc_notify_create_opts, xtc_barrier_create_opts,
      xtc_net_apply_tcp_opts_ex, xtc_lrlock_create_ex and
      xtc_alrlock_create_ex), renamed xtc_recv_match_ex to
      xtc_recv_match_info, and removed xtc_recv_match_since
      (docs/upgrading-3.0.md, "Folded names").

7. LIFECYCLE (one meaning per verb)
   L1 create/destroy: the library allocates and frees a handle.
      init/fini: caller-owned storage or a process-global facility.
      open/close: a handle bound to an external resource.
   L2 start: begin a proc-backed handle and return.  run: block the
      calling thread driving it.  stop: request termination,
      non-blocking, any thread.
   L3 join: wait for a proc-backed handle to exit, then free it.  After
      a timeout the handle is still valid.
   L4 shutdown: stop accepting new work; existing work drains.
   L5 detach: give up the handle while the thing continues.  cancel: stop
      the thing.  Every handle the library hands out has one release
      (destroy, join or detach).
   L6 Regions: enter/leave or <x>_begin/<x>_end.  Locks: lock/unlock or
      acquire/release, one pair per family.
   L7 Destructors return void and never fail; NULL is a no-op.
   L8 A call in the wrong lifecycle state or calling context returns
      XTC_E_STATE; it never returns XTC_OK having done nothing.

8. ARGUMENTS AND WAITS
   A1 [REVIEW] Handle first, then inputs, then timeout_ns, then
      out-parameters named out or out_<x>.  (The receive and call shapes
      that put the timeout last are grandfathered.)
   A2 [REVIEW] A wait takes `int64_t timeout_ns`, relative, documented
      in the one sentence xtc_base.h defines: "timeout_ns: XTC_FOREVER
      waits until <the event>, XTC_NOWAIT tries once, a positive value
      bounds the wait."  An absolute time is `int64_t deadline_ns` on
      xtc_clock_mono, taken by a function named _deadline, "an
      xtc_clock_mono time; negative: none".  No other sentinel.
   A3 [REVIEW] Byte lengths are size_t, offsets int64_t.

9. OUTCOMES
   E1 [REVIEW] A function that can fail returns int: XTC_OK or a
      negative XTC_E_*.  Counts and results go through out-parameters
      written only on XTC_OK; a new name never returns a count, an fd or
      a bool in the int.  OS errors become XTC_E_SYS(errno).  The shipped
      names that broke this got an out-parameter twin in 2.9, and 3.0
      removed the old ones (xtc_aio_open_fd for xtc_aio_open,
      xtc_runtime_tuning_visit), except the p-named data calls, which
      keep their names with the twin's out-parameter
      (xtc_aio_pread/_pwrite/_preadv/_pwritev);
      xtc_net and xtc_tls already comply.  The diagnostics (xtc_pg_count,
      xtc_pg_wake, xtc_inspect_pars, xtc_tls_session_reused,
      xtc_tls_wants_read/_write) keep their form (3.0 decision 4).
   E2 [REVIEW] One code per condition: INVAL a bad argument value only;
      STATE the wrong lifecycle state or calling context; NOTFOUND a
      name, pid or key that does not resolve; EXIST already present;
      AGAIN would block or full; TIMEDOUT the caller's timeout_ns or
      deadline_ns ran out; CLOSED the object was shut down; RESOURCE a
      configured cap; NOMEM; IO; NOSYS; SYS(e).
   E3 [REVIEW] A call added in 2.8 or later returns XTC_E_TIMEDOUT for a
      wait that runs out and XTC_E_CLOSED for a closed object.  The calls
      that predate them keep XTC_E_AGAIN (and their own closed code), and
      their pages say so; xtc_err_is_timeout accepts both.
   E4 [REVIEW] A void function cannot fail.  Pointer returns only for
      allocators and borrowed accessors; NULL means one documented thing.
   E5 [REVIEW] Library code never writes to stderr; diagnostics go to
      the logger or the tail ring.

10. CONFIGURATION
   G1 [GATE] Creation-time options are a size-first xtc_<h>_opts_t
      (`size_t size` first) with exactly one initializer,
      XTC_<H>_OPTS_INIT; NULL means defaults.  The three structs that
      shipped otherwise are listed in scripts/api_conventions.py.
   G2 [REVIEW] Run-time knobs on a handle are set_/get_ pairs, both or
      neither; each says "any time" or "before <event>", and too late is
      XTC_E_STATE.
   G3 [REVIEW] Process-global state is configured only through
      xtc_runtime_set_/get_.

11. CONTEXT
   X1 [GATE] Every declaration in an installed header carries one tag,
      `@context TAG`, in the comment above it (a group comment may name
      functions per tag: `@context FIBER xtc_foo_wait`), and every man3
      page that names a tagged function has a CONTEXT section generated
      from the tags (python3 scripts/context_tags.py --man).  The tags:
        ANY     any thread, on or off a loop; does not wait long
        THREAD  blocks the calling OS thread; not from a fiber
        LOOP    on the loop's own thread; does not park
        FIBER   parks the calling fiber (a coroutine or a proc); off a
                fiber it blocks the OS thread, or refuses (its page says)
        PROC    needs the calling proc's identity (mailbox, links,
                cancellation, recovery); off a proc it is refused
                (XTC_E_STATE for new names, XTC_E_INVAL for the old)
        HANDLER only inside the callback or handler its page names;
                must not park
   X2 [REVIEW] A lock is fiber-safe if and only if a contended acquire
      parks.  Nothing tagged THREAD is the recommended choice for code
      on a loop.
   X3 [REVIEW] The simulator and production run the same wait
      semantics.  A comment that disagrees with the code is a bug in the
      comment, fixed in the next patch.

12. OWNERSHIP
   O1 [REVIEW] A returned pointer is borrowed unless the name ends
      _copy/_dup or the page says "free with xtc_free".
   O2 [REVIEW] _owned means one thing: on XTC_OK the library owns the
      buffer; on any error the caller still does.
   O3 [REVIEW] A void * the caller stores in the library is never
      dereferenced or freed by it.

13. HEADERS AND DOCS
   H1 [GATE] Every function in an installed header is XTC_API, every
      installed header has extern "C" and compiles alone as C11 and C++
      (test_header_api.sh, test_header_alone.sh, test_header_cxx.sh).
   H2 [GATE] xtc.h includes every stable header (test_umbrella.sh).
   H3 [GATE] Every public function is named in a man3 page and
      `man 3 <function>` resolves (test_man_coverage.sh,
      test_man_links.sh).

14. TESTABILITY
   T1 Every new safety property ships with a planted bug
      (XTC_DST_BUG_*) that DST catches within K seeds (yardstick 4).
   T2 A buggify site may only produce an outcome the API's contract
      permits in production.

## C++: coexistence only (gate: test/dist/test_header_cxx.sh, in make check + CI)

libxtc is a C11 library with no C++ API (maintainer decision
2026-11-14).  Someone who wants this kind of runtime in C++ should use
Seastar.  What C++ gets is coexistence, and only that:

- Every installed header (LIB_HDRS_PUBLIC in dist/Makefile.in, the same
  list as meson.build's install_headers) wraps its declarations in
  `#ifdef __cplusplus` / `extern "C" {` / `#endif`, opened after the
  header's includes and closed before its include guard's `#endif`.
  No `#include` inside the block.  A new installed header gets the
  block in the commit that adds it.
- Every installed header compiles alone in a C++ translation unit, and a
  C++ program that includes all of them links against libxtc.a and
  runs.  test_header_cxx.sh checks both (g++ and clang++, C++11 and
  C++20) and the MSVC targets; dist/build_msvc.bat does the same with
  cl /TP.  test/msvc/cxx_coexist.cpp must include exactly
  LIB_HDRS_PUBLIC (the gate fails otherwise).
- Do NOT add C++-only features: no overloads, templates, `extern "C++"`,
  `constexpr`, `decltype`, C++ spellings of a C macro, or C++-specific
  behaviour.  A C convenience that C++ cannot compile (a `_Generic`
  macro, a static inline helper) goes inside `#ifndef __cplusplus`, so
  a C++ unit simply does not see it: xtc_logf and all of xtc_atomic.h
  and xtc_compiler.h are C only.
- Do NOT add C++ tests beyond that gate.

## Documentation site (docs/, Jekyll, both Pages)

The docs/ tree is a Jekyll site that builds and deploys to BOTH GitHub
Pages and Codeberg Pages.  It reads as a BerkeleyDB-reference-manual +
O'Reilly Getting-Started hybrid: narrative that walks a newcomer into
the code AND the philosophy, with many worked snippets (short to long,
easy to complex), demonstrating benefits and calling out the
alternatives deliberately NOT chosen.  It cross-links to the man pages
and into the source.  A separate "Examples" section documents each
./examples/* program (what it is, the design decisions, the trade-offs).

Every code snippet in the docs MUST compile and run -- doc code is a
RELEASE GATE.  Snippets live as real files under docs/_includes/snippets/ and are
built+run by test/docs/test_doc_snippets.sh (wired into make check and
CI).  A snippet that will not build or a doc that promises behavior the
snippet does not demonstrate is a release blocker, exactly like the API
discipline gate.  Never paste code into a doc page that is not backed by
a tested snippet file.

The gate enforces this on the pages too (docs/**/*.md and README.md).
Include, don't paste: a program goes in docs/_includes/snippets/NN_name.c
and the page uses `{% include snippet.html file=... %}`; the two pages a
forge shows as plain Markdown (README.md, docs/getting-started.md) carry
a `<!-- snippet: NN_name.c -->` line above a copy, which must equal the
file's "full" region.  Every other ```c block needs `<!-- fragment -->` on
the line above it, or the gate fails naming the page and line.  Output a
page shows lives in NN_name.out beside its snippet (`{% include
output.html file=... %}`, or `<!-- output: NN_name.out -->` above a copy);
the gate runs the snippet and diffs it against the file, so the real
output wins.  The normalizer in the gate rewrites only a value the page
says varies, one commented rule per value.

DEFERRED (revisit later, do NOT attempt now): the in-page live,
editable, re-runnable WASM playground, and making WASM a tested libxtc
target.  Recorded 2026-07; explicitly out of scope for the current docs
work.  When revisited it is its own phase (emscripten + Asyncify + the
sim backend + a wasm CI job) BEFORE any in-browser editor.

## Code Style

BSD KNF as encoded in `.clang-format`.  ASCII-only in source, docs,
comments, and commit messages.

See .agent-steering-domains.md for domain-specific steering (local).
