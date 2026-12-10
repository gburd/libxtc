#!/usr/bin/env python3
"""Census: which exported functions have a use case in an example.

The rule (the 2026-12 API program, decision 6): every exported function is
called from a program a user would run or read, that is a NON-test,
non-bench source under examples/, or from a documentation snippet under
docs/_includes/snippets/ that test/docs/test_doc_snippets.sh compiles and
runs.  A test does not count: the question is whether anyone has shown
what the function is for, not whether it executes.

The method is the audit's (R3-CONSUMERS.md, Evidence A), shared with
scripts/gen_api_index.py so the API index and this gate cannot disagree:
the export list is the `XTC_API ... xtc_name(` declarations in
src/inc/xtc*.h; a use is a whole-word mention after comments, string
literals, and #include lines are stripped; examples/06_sqlxtc/lime (the
vendored parser generator) and the test, bench, and load-generator sources
are left out.  A snippet whose first line says `SNIPPET: compile-only` is
not run, so it does not count either.

The exceptions are one file, test/dist/example_reach_allow.txt, and there
are two kinds:

  <pattern> dst <reason>
      A name matching the pattern (a glob, e.g. xtc_sim_*) also counts
      when it is reached from an example's own DST or injection program:
      a source under examples/ whose file name says dst or inject (e.g.
      examples/20_jobq/dst.c).  The simulator's use case is a test, but
      the test must be a program in examples/, not libxtc's test/.
  <name> deprecated <replacement>
      A deprecated function's use case is its replacement's.  The line
      must name the replacement its XTC_DEPRECATED message names.

A malformed or stale allowlist line (a pattern that matches no export, a
deprecated line for a live name or with the wrong replacement) is always
an error.  An uncovered name is an error only with --check; --report
prints the count, so the gate can run before the examples are complete.

Usage:
  example_reach.py --check            exit 1 and list every uncovered name
  example_reach.py --report           print the count, exit 0 (gate mode)
  example_reach.py --list [HEADER..]  list uncovered names, by header,
                                      optionally only for the headers named
"""

import argparse
import fnmatch
import os
import re
import sys

# The census imports its method from gen_api_index.py; keep the import
# from leaving a __pycache__ in the source tree (make check runs this).
sys.dont_write_bytecode = True
import gen_api_index as idx  # noqa: E402

ALLOW = os.path.join(idx.ROOT, "test", "dist", "example_reach_allow.txt")
TAG = "  [example-reach]"


def is_dst_program(rel):
    """True for an example's DST or fault-injection program (by file name)."""
    base = os.path.basename(rel)
    return re.search(r"(^|_)dst|inject", base) is not None


def snippet_runs(rel):
    """True unless the snippet is marked compile-only on its first line."""
    with open(os.path.join(idx.SNIPPETS, rel), encoding="latin-1") as f:
        return "SNIPPET: compile-only" not in f.readline()


def uses():
    """Return (names used by programs and snippets, names used by DST programs).

    Both are sets of every xtc_* word found, exported or not; the caller
    intersects them with the export list.
    """
    used, dst = set(), set()
    lime = os.path.join(idx.EXAMPLES, "06_sqlxtc", "lime")
    for rel, text in idx.sources(idx.EXAMPLES, {lime}):
        words = set(idx.WORD.findall(text))
        if is_dst_program(rel):
            dst |= words
        else:
            used |= words
    for rel, text in idx.sources(idx.SNIPPETS, set()):
        if snippet_runs(rel):
            used |= set(idx.WORD.findall(text))
    return used, dst


def read_allowlist(path, decls):
    """Parse the allowlist; return (dst patterns, deprecated names, errors).

    Each error is one line of text naming the allowlist line and what is
    wrong with it.
    """
    patterns, deprecated, errors = [], set(), []
    if not os.path.exists(path):
        return patterns, deprecated, ["%s: missing" % path]
    for n, line in enumerate(open(path, encoding="ascii"), 1):
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        f = line.split(None, 2)
        where = "example_reach_allow.txt:%d" % n
        if len(f) < 3:
            errors.append("%s: want '<name> dst|deprecated <reason>'" % where)
        elif f[1] == "dst":
            if not any(fnmatch.fnmatchcase(d, f[0]) for d in decls):
                errors.append("%s: %s matches no export (stale)" % (where, f[0]))
            patterns.append(f[0])
        elif f[1] == "deprecated":
            errors += check_deprecated(where, f[0], f[2].split()[0], decls)
            deprecated.add(f[0])
        else:
            errors.append("%s: kind %r is not dst or deprecated" % (where, f[1]))
    return patterns, deprecated, errors


def check_deprecated(where, name, repl, decls):
    """Return the errors of one `<name> deprecated <replacement>` line."""
    if name not in decls:
        return ["%s: %s is not exported (stale)" % (where, name)]
    msg = decls[name][2]
    if msg is None:
        return ["%s: %s is not deprecated (stale)" % (where, name)]
    named = idx.WORD.findall(msg)
    if not named or named[0] != repl:
        return ["%s: %s's XTC_DEPRECATED says %r, not %s" % (where, name, msg, repl)]
    return []


def census():
    """Return (exports, uncovered names, allowlist errors)."""
    decls = idx.declarations()
    patterns, deprecated, errors = read_allowlist(ALLOW, decls)
    used, dst = uses()
    uncovered = []
    for fn in sorted(decls):
        if fn in used or fn in deprecated:
            continue
        if fn in dst and any(fnmatch.fnmatchcase(fn, p) for p in patterns):
            continue
        uncovered.append(fn)
    return decls, uncovered, errors


def by_header(decls, names, only):
    """Return [(header, [names])] for the uncovered names, header order."""
    out = {}
    for fn in names:
        hdr = decls[fn][0]
        if not only or hdr in only:
            out.setdefault(hdr, []).append(fn)
    return sorted(out.items())


def main():
    """Run the census in the mode the command line asks for."""
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    mode = ap.add_mutually_exclusive_group(required=True)
    mode.add_argument("--check", action="store_true", help="fail on any gap")
    mode.add_argument("--report", action="store_true", help="print the count")
    mode.add_argument("--list", action="store_true", help="list the gaps")
    ap.add_argument("headers", nargs="*", help="with --list: only these headers")
    args = ap.parse_args()
    if not os.path.isdir(os.path.join(idx.EXAMPLES, "06_sqlxtc")):
        print("%s SKIP: examples submodule not checked out" % TAG)
        return 0
    decls, uncovered, errors = census()
    for e in errors:
        print("%s FAIL: %s" % (TAG, e), file=sys.stderr)
    if args.list:
        for hdr, names in by_header(decls, uncovered, set(args.headers)):
            print("%s %d" % (hdr, len(names)))
            for fn in names:
                print("    %s" % fn)
        return 1 if errors else 0
    if args.check and uncovered:
        print(
            "%s FAIL: %d exported function(s) no example or snippet uses:"
            % (TAG, len(uncovered)),
            file=sys.stderr,
        )
        for hdr, names in by_header(decls, uncovered, set()):
            print("        %s: %s" % (hdr, " ".join(names)), file=sys.stderr)
        print(
            "        Use each in an example program (examples/, not a test)"
            " or a running doc snippet;",
            file=sys.stderr,
        )
        print(
            "        see scripts/example_reach.py for the rule and the allowlist.",
            file=sys.stderr,
        )
        return 1
    if errors:
        return 1
    if uncovered:
        print(
            "%s INFO: %d of %d exported functions have no example use yet"
            " (not enforced; scripts/example_reach.py --list names them)"
            % (TAG, len(uncovered), len(decls))
        )
        return 0
    print("%s OK: all %d exported functions have an example use" % (TAG, len(decls)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
