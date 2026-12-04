# dist/libxtc_mapfile.awk -- turn dist/libxtc.map into an illumos mapfile.
#
# Copyright (c) 2026, The XTC Project
# Use of this source code is governed by the ISC License.
#
# The illumos link-editor does not read a GNU version script.  It takes a
# version 2 mapfile (-M), whose SYMBOL_VERSION blocks say the same thing
# as the script's nodes, except that a global symbol must be NAMED: the
# mapfile has no glob but the `*` of a local section.  So the version
# script stays the one source of truth and this script writes the mapfile
# from it at build time, expanding each glob into the names it matches.
#
# Usage: awk -f libxtc_mapfile.awk SYMS libxtc.map > libxtc.mapfile
#   SYMS is `nm -P -g` over the library's objects ("name type value size",
#   either nm; a line with one field, gnm's per-object header, is skipped).
#
# The rules follow GNU ld's reading of the script:
#   - a name a node lists explicitly binds to that node, before any glob
#     (dist/libxtc.map's POLICY relies on it), so a glob's expansion skips
#     every name some node lists;
#   - a name the objects do not define is left out (lld rejects one, the
#     illumos ld warns about it, and GNU ld ignores it: leaving it out is
#     what all three end up doing);
#   - the local `*` of the base node hides everything else.

# Pass 1: the defined global symbols, in nm's order (deterministic).
FNR == NR {
	if (NF >= 2 && $2 != "U" && $2 != "u" && $2 != "w" && $2 != "v" &&
	    !($1 in defined)) {
		defined[$1] = 1
		order[++ndef] = $1
	}
	next
}

# Pass 2: the version script.  Skip its comment block.
incomment {
	if ($0 ~ /\*\//)
		incomment = 0
	next
}
/^[ \t]*\/\*/ {
	if ($0 !~ /\*\//)
		incomment = 1
	next
}
/^[ \t]*$/ {
	out[++nout] = ""
	next
}
/^XTC_[0-9.]+[ \t]*\{/ {
	out[++nout] = "SYMBOL_VERSION " $1 " {"
	next
}
/^[ \t]*global:/ {
	section = "global"
	out[++nout] = "\tglobal:"
	next
}
/^[ \t]*local:/ {
	section = "local"
	out[++nout] = "\tlocal:"
	next
}
/^}/ {
	out[++nout] = $0
	next
}
{
	name = $1
	sub(/;$/, "", name)
	if (section == "local") {
		out[++nout] = "\t\t" name ";"
	} else if (name ~ /\*/) {
		# A glob: expanded at the end, once every explicit name is known.
		out[++nout] = "\tGLOB " name
	} else {
		explicit[name] = 1
		if (name in defined)
			out[++nout] = "\t\t" name ";"
	}
}

END {
	print "$mapfile_version 2"
	for (i = 1; i <= nout; i++) {
		if (out[i] !~ /^\tGLOB /) {
			print out[i]
			continue
		}
		re = substr(out[i], 7)
		gsub(/\*/, ".*", re)
		re = "^" re "$"
		for (j = 1; j <= ndef; j++)
			if (order[j] ~ re && !(order[j] in explicit) &&
			    !(order[j] in globbed)) {
				globbed[order[j]] = 1
				print "\t\t" order[j] ";"
			}
	}
}
