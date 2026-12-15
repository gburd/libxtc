#!/usr/bin/env python3
"""The mechanical API conventions (AGENTS.md "API conventions"), checked.

Rules for the names a release adds (every function a 2.x minor listed in
a dist/libxtc.map node at or above FIRST_NODE, and, since 3.0 restarted
the map at one XTC_3.0 node, every declared name that is not in
scripts/shipped-2.x.txt) and for every *_opts_t struct:

  C1  the declaration carries an @context tag (scripts/context_tags.py)
  C2  no inline function-pointer parameter: a callback is a typedef that
      ends in _fn
  C3  every parameter is named
  C4  every function-pointer typedef in an installed header ends in _fn
  C5  an xtc_*_opts_t struct is size-first (its first member is `size_t
      size`) and has an XTC_*_OPTS_INIT initializer

C1-C3 apply to new names only; C4 and C5 apply to every type, with the
types that predate the rule listed in GRANDFATHERED.  A justified
exception carries /* XTC_API_OK: reason */ on the declaration's line.
Exit 1 naming each violation.  Run by test/dist/test_api_conventions.sh
(make check); --self-test checks the checker against planted faults.
"""

import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# No scripts/__pycache__ in the source tree from the import below.
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(ROOT, "scripts"))
import context_tags as ct  # noqa: E402

MAP = os.path.join(ROOT, "dist", "libxtc.map")
SHIPPED = os.path.join(ROOT, "scripts", "shipped-2.x.txt")
# The node the rules start at: names in earlier nodes shipped before them.
FIRST_NODE = (2, 8)
# Option structs that shipped before C5, with what they lack.  Removing one
# from the list is the way to hold it to the rule after it is fixed.
GRANDFATHERED = {
    "xtc_batch_opts_t": "uint32_t size (experimental)",
    "xtc_batch_async_opts_t": "uint32_t size (experimental)",
    "xtc_iosched_opts_t": "not size-first, no _INIT",
    "xtc_lockmgr_opts_t": "not size-first (frozen lock layer)",
    "xtc_lrlock_opts_t": "not size-first, no _INIT",
}
FNPTR = re.compile(r"\(\s*\*\s*\w*\s*\)\s*\(")
NAME = re.compile(r"\b(xtc_[A-Za-z0-9_]+)\s*\(")


def shipped_2x():
    """{name: held to C1-C3} for the names an installed header of v2.9.0
    declared; a "new " line was in XTC_2.8 or later there."""
    out = {}
    for line in open(SHIPPED, encoding="ascii"):
        w = line.split()
        if w and not line.startswith("#"):
            out[w[-1]] = w[0] == "new"
    return out


def new_names():
    """Function names in the map at or above FIRST_NODE, and the declared
    names 2.x never shipped (a 3.x addition)."""
    out, node = set(), None
    for line in open(MAP, encoding="ascii"):
        m = re.match(r"^XTC_(\d+)\.(\d+)\s*\{", line)
        if m:
            node = (int(m.group(1)), int(m.group(2)))
            continue
        m = re.match(r"^\s+(xtc_[A-Za-z0-9_]+);", line)
        if m and node is not None and node >= FIRST_NODE:
            out.add(m.group(1))
    if os.path.exists(SHIPPED):
        old = shipped_2x()
        for h in ct.installed_headers():
            lines = open(os.path.join(ct.INC, h), encoding="ascii").read()
            for (_, _, name) in ct.declarations(lines.split("\n")):
                if old.get(name, True):
                    out.add(name)
    return out


def params(decl):
    """The parameter list of a declaration, split at top-level commas."""
    m = NAME.search(decl)
    i = decl.index("(", m.end() - 1) + 1
    depth, cur, out = 1, "", []
    for ch in decl[i:]:
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
            if depth == 0:
                break
        if ch == "," and depth == 1:
            out.append(cur.strip())
            cur = ""
        else:
            cur += ch
    out.append(cur.strip())
    return [p for p in out if p and p != "void" and p != "..."]


def unnamed(p):
    """True when parameter text p declares a type with no name."""
    if FNPTR.search(p):
        return re.search(r"\(\s*\*\s*\w+\s*\)", p) is None
    p = re.sub(r"\[[^\]]*\]", "", p).strip()
    words = re.findall(r"[A-Za-z_][A-Za-z0-9_]*|\*", p)
    if len(words) < 2:
        return True
    last = words[-1]
    return last == "*" or last in ("int", "char", "long", "short",
                                   "unsigned", "signed", "double", "float",
                                   "size_t", "void") or \
        last.endswith("_t") or last in ("const", "struct", "enum")


def check_text(path, text, fresh, tags):
    """Violations in one header's text."""
    errs = []
    lines = text.split("\n")
    for (i, j, name) in ct.declarations(lines):
        decl = " ".join(lines[i:j + 1])
        if "XTC_API_OK" in decl or name not in fresh:
            continue
        where = "%s:%d: %s" % (path, i + 1, name)
        if name not in tags:
            errs.append(where + ": C1 no @context tag")
        for p in params(decl):
            if FNPTR.search(p):
                errs.append(where + ": C2 inline function-pointer parameter"
                            " (%s); typedef it as an xtc_*_fn" % p)
            elif unnamed(p):
                errs.append(where + ": C3 unnamed parameter (%s)" % p)
    for m in re.finditer(r"typedef\s+[^;{}]*?\(\s*\*\s*(\w+)\s*\)\s*\(", text):
        if not m.group(1).endswith("_fn"):
            errs.append("%s: C4 function-pointer typedef %s does not end in"
                        " _fn" % (path, m.group(1)))
    for (body, name) in opts_structs(lines):
        if name in GRANDFATHERED:
            continue
        body = re.sub(r"/\*.*?\*/", "", body, flags=re.S)
        first = [x for x in body.split(";") if x.strip()][0].split()
        init = name[:-2].upper() + "_INIT"
        if first != ["size_t", "size"]:
            errs.append("%s: C5 %s is not size-first (first member: %s)"
                        % (path, name, " ".join(first)))
        if not re.search(r"#\s*define\s+" + init + r"\b", text):
            errs.append("%s: C5 %s has no %s" % (path, name, init))
    return errs


def opts_structs(lines):
    """[(body, name)] of each `typedef struct ... { } xtc_*_opts_t;`: the
    closing line names it, and the body runs back to the nearest
    `typedef struct ... {` line above."""
    out = []
    for i, line in enumerate(lines):
        m = re.match(r"^\}\s*(xtc_\w+_opts_t)\s*;", line)
        if m is None:
            continue
        k = i
        while k >= 0 and not re.match(r"^typedef struct\b.*\{", lines[k]):
            k -= 1
        out.append(("\n".join(lines[k + 1:i]), m.group(1)))
    return out


def run(paths, fresh):
    tags, _ = ct.all_tags()
    errs = []
    for p in paths:
        errs += check_text(os.path.relpath(p, ROOT),
                           open(p, encoding="ascii").read(), fresh, tags)
    return errs


def self_test():
    """The checker must see one planted fault of each kind."""
    bad = ("typedef int (*xtc_t_cb)(void *);\n"
           "typedef struct xtc_t_opts {\n\tint n;\n} xtc_t_opts_t;\n"
           "/* @context ANY */\n"
           "XTC_API int xtc_t_new(int (*cb)(void *), void *);\n"
           "XTC_API int xtc_t_untagged(int x);\n")
    errs = check_text("fixture.h", bad, {"xtc_t_new", "xtc_t_untagged"},
                      {"xtc_t_new": ("fixture.h", "ANY")})
    want = ["C1 no @context", "C2 inline", "C3 unnamed", "C4 ", "C5 xtc_t_opts_t"
            " is not size-first", "has no XTC_T_OPTS_INIT"]
    missing = [w for w in want if not any(w in e for e in errs)]
    good = ("typedef int (*xtc_t_fn)(void *u);\n"
            "typedef struct xtc_u_opts {\n\tsize_t size;\n} xtc_u_opts_t;\n"
            "#define XTC_U_OPTS_INIT { .size = sizeof(xtc_u_opts_t) }\n"
            "/* @context ANY */\n"
            "XTC_API int xtc_t_ok(xtc_t_fn fn, void *user, const char *name,"
            " int (*out)[4]);\n")
    gerrs = check_text("good.h", good, {"xtc_t_ok"},
                       {"xtc_t_ok": ("good.h", "ANY")})
    if missing or gerrs:
        print("  [conventions] FAIL: self-test: missed %s; false alarms %s"
              % (missing, gerrs), file=sys.stderr)
        return 1
    return 0


def main():
    if self_test():
        return 1
    hdrs = [os.path.join(ct.INC, h) for h in ct.installed_headers()]
    errs = run(hdrs, new_names())
    for e in errs:
        print("  [conventions] FAIL: " + e, file=sys.stderr)
    if errs:
        return 1
    print("  [conventions] OK: %d names added from XTC_%d.%d on follow C1-C3;"
          " every callback typedef ends in _fn; every opts struct is"
          " size-first with an _INIT (%d grandfathered)"
          % (len(new_names()), FIRST_NODE[0], FIRST_NODE[1], len(GRANDFATHERED)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
