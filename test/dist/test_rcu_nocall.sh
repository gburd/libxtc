#!/bin/sh
# test/dist/test_rcu_nocall.sh -- the rcu fork handler makes NO CALL.
#
# Why this is a gate and not a comment: the property is load-bearing and
# it has broken three times during development.  On FreeBSD
# pthread_cond_init allocates with the public, interposable calloc, and
# libthr runs child handlers in registration order, so libxtc's
# load-time handler runs while the prepare handler of an allocator
# registered later still holds that allocator's lock.  A handler that
# called into the allocator would hang every fork child of every program
# linked against libxtc (measured: REREVIEW-lts218 B2).  Each of the
# three breakages was a compiler's choice, not a source change anyone
# would notice in review -- clang -O2 turning a loop of NULL stores into
# `call memset`, clang -O0 emitting six `call memcpy` for struct
# assignments, gcc -O0 emitting calls to two static helpers -- and each
# was caught by a person disassembling by hand.  Nothing would have
# caught the fourth.
#
# So: disassemble __rcu_atfork_child out of the BUILT library and fail on
# anything that transfers control out of it.  A call instruction is one.
# So is a TAIL BRANCH, which is worse, because it never comes back: the
# compiler emits one whenever the call is the handler's last statement,
# and a table clear at the end of the handler is exactly that shape.
# Measured: gcc -O2 turned a `memset` of the owner table into
# `jmp memset@plt`, which a mnemonic list of calls alone does not see.
#
# What a tail branch looks like, which is why the test below is not a
# single pattern.  A DIRECT one on x86 (jmp), arm64 (b), riscv (j) and
# POWER (b) disassembles with the operand of a LOCAL branch -- the text
# names this very function at the next instruction -- and only the
# relocation on the following line names the callee (R_X86_64_PLT32,
# R_AARCH64_JUMP26, R_PPC64_REL24, X86_64_RELOC_BRANCH on Mach-O).  So a
# branch is judged by its relocation when it has one and by its operand
# text otherwise.  An INDIRECT one (x86 `jmp *%rax`, arm64 `br x8`,
# riscv's `auipc`+`jr t1` pair, POWER `bctr`) names nothing at all:
# nothing can show its target is inside the handler, so it fails.  The
# shipped builds contain no indirect branch in this function (measured on
# gcc and clang, -O0 through -O3, static and shared), and a jump table
# that appeared in one would fail here rather than pass -- deliberately,
# because an unreadable branch is not a proven property.
#
# NB: one mnemonic is two instructions.  `blr` is arm64's
# branch-with-link to a register, an indirect CALL, and POWER's branch to
# the link register, the ordinary RETURN that ends every function there.
# Only the arm64 one takes an operand, which is how they are told apart;
# counting both would fail every POWER build.
#
# Both objects are read, and the whole function in each.  A compiler
# suffixes the symbol (`.lto_priv.0` under -flto, `.llvm.1234` under
# clang LTO, `.cold`/`.part.0` when it splits the function), prefixes it
# on Mach-O (`___rcu_atfork_child`), and on riscv breaks the body into
# assembler-local blocks (`.LBB0_1`, `.Lpcrel_hi0`) because the branch
# relocations need named targets.  All three are the same function, so
# the scan follows them; a label that is none of them ends it.  And
# llvm-objdump labels the Mach-O block at address 0 `ltmp0` rather than
# by name, so an object whose disassembly has no block of this function
# is read again by the ADDRESS nm reports, before the gate will believe
# the handler is absent.
#
# An LTO archive holds IR rather than machine code, so the symbol is
# absent from libxtc.a while the shared object DOES carry the handler.
# The archive's missing symbol therefore must not end the gate, or it
# passes vacuously on the only object that ships.
#
# Skips rather than fails when the property cannot be read anywhere: an
# instrumented build (a sanitizer runtime DOES instrument the handler,
# which is why test_rcu skips the fork cases under TSan), a target with
# no fork and so no handler (Windows), a toolchain with no disassembler,
# or an LTO archive with no shared object beside it (the tree then holds
# no machine code at all; the consumer's final link makes it).
#
# Env: XTC_BUILD_DIR (the build tree; default .), CC.
set -u
B=${XTC_BUILD_DIR:-.}
CC=${CC:-cc}
A=$B/libxtc.a
SYM=__rcu_atfork_child

if [ ! -f "$A" ]; then
	echo "  [rcu_nocall] SKIP: no $A"
	exit 0
fi
# GNU binutils on illumos installs only gobjdump.
OBJDUMP=
for o in objdump gobjdump; do
	if command -v "$o" >/dev/null 2>&1; then
		OBJDUMP=$o
		break
	fi
done
if [ -z "$OBJDUMP" ]; then
	echo "  [rcu_nocall] SKIP: no objdump (nor gobjdump)"
	exit 0
fi

# An instrumented build calls into its runtime from every function.
CF=$(sed -n 's/^CFLAGS[[:space:]]*=[[:space:]]*//p' "$B/Makefile" 2>/dev/null)
case "$CF" in
*-fsanitize=*|*--coverage*|*-fprofile*)
	echo "  [rcu_nocall] SKIP: instrumented build"
	exit 0 ;;
esac

W=$(mktemp -d "${TMPDIR:-/tmp}/xtc_rcu_nocall.XXXXXX") || exit 1
trap 'rm -rf "$W"' EXIT INT TERM

# leaves_in OBJ [MEMBER ADDRS]: every instruction of SYM in OBJ that
# transfers control out of it, one per line in $W/bad.  Prints the count,
# or "nosym" when OBJ holds no machine code for SYM.  MEMBER and ADDRS,
# when given, are the archive member holding SYM and the addresses nm
# reports for it there: llvm-objdump labels the Mach-O block at address 0
# `ltmp0` rather than by name, so a function emitted first would
# otherwise read as absent.  They are consulted only on the second pass,
# when the name found nothing, and only inside that one member, because
# an address in an archive is per-member and another member's function
# sits at the same one.
#
# The two objdumps in use disagree about fields.  GNU puts the whole
# instruction in the field after the address (`jmp    78a <sym+0x3ba>`);
# llvm (which is `objdump` on macOS) puts the mnemonic in its own field
# and the operands in the next.  So the mnemonic is the first word after
# the address and the operand text is everything after it, which reads
# the same under both.  A relocation line starts with a TAB under both,
# where an instruction line starts with spaces, and names its target
# last.
leaves_in() {
	: > "$W/bad"
	"$OBJDUMP" -dr --no-show-raw-insn "$1" > "$W/dis" 2>/dev/null || {
		echo nosym; return; }
	awk -v sym="$SYM" -v member="${2:-}" -v addrs="${3:-}" '
		function bare(n) { sub(/^_+/, "", n); return n }
		# This function, under any of the names a compiler gives it:
		# itself, a Mach-O underscore prefix, a suffixed part, or the
		# placeholder label llvm-objdump prints for the Mach-O block
		# we matched by address (`ltmp0`), which its own local
		# branches then name.
		function isself(n)
		{
			n = bare(n)
			if (n in alias)
				return 1
			return n == s || index(n, s ".") == 1
		}
		# A block the function body continues into: an
		# assembler-local label (riscv splits the body into them).
		function iscont(n)
		{
			return n ~ /^\.L/ || n ~ /^L[0-9]/ || n ~ /^\$[dx]$/
		}
		# The symbol an operand or a relocation names, without the
		# +0x.. offset; "" when there is no symbolic target.
		function target(op,   t)
		{
			if (!match(op, /<[^<>]*>[^<>]*$/))
				return ""
			t = substr(op, RSTART + 1)
			sub(/>.*$/, "", t)
			sub(/[-+]0x[0-9a-f]+$/, "", t)
			return t
		}
		# Judge the pending branch now that we know whether a
		# relocation followed it.  rel is the relocation target, ""
		# when there was none.
		function resolve(rel,   t)
		{
			if (br == "")
				return
			if (rel != "") {
				sub(/[-+]0x[0-9a-f]+$/, "", rel)
				# A relocation to a section (.data+0x24) or to
				# a local block is this function; a named one
				# is the callee the linker patches in.
				if (!iscont(rel) && substr(rel, 1, 1) != "." &&
				    !isself(rel))
					print "            " br " -> " rel
				br = ""
				return
			}
			if (brind) {
				print "            " br " (indirect)"
			} else {
				t = target(br)
				if (t == "" || (!isself(t) && !iscont(t)))
					print "            " br
			}
			br = ""
		}
		BEGIN {
			s = bare(sym)
			n = split(addrs, a, " ")
			for (i = 1; i <= n; i++)
				at[a[i]] = 1
			# With no member named, every block is in scope; with
			# one, only its own, so an address matches there alone.
			inmem = (member == "")
		}
		# An archive member header, under either objdump: the member
		# name, optionally wrapped as `libxtc.a(member.o)`.
		/^[^ \t]+\.o:[ \t]*(file format|$)/ ||
		/^[^ \t]+\.a\([^)]+\.o\):[ \t]*file format/ {
			resolve("")
			f = 0
			if (member == "") {
				inmem = 1
				next
			}
			mem = $1
			sub(/:$/, "", mem)
			sub(/^.*\(/, "", mem)
			sub(/\)$/, "", mem)
			inmem = (mem == member)
			next
		}
		/^[0-9a-f]+ <[^<>]*>:$/ {
			resolve("")
			name = $0
			sub(/^[0-9a-f]+ </, "", name)
			sub(/>:$/, "", name)
			addr = $1
			sub(/^0+/, "", addr)
			if (addr == "")
				addr = "0"
			if (isself(name)) {
				f = seen = 1
			} else if (inmem && (addr in at)) {
				f = seen = 1
				alias[bare(name)] = 1
			} else if (!(f && iscont(name))) {
				f = 0
			}
			next
		}
		!f { next }
		/^\t/ { resolve($NF); next }   # a relocation line
		{
			resolve("")
			line = $0
			sub(/^[^:]*:[ \t]*/, "", line)   # drop the address
			n = split(line, a, /[ \t]+/)
			if (n < 1)
				next
			m = a[1]
			# `blr` is TWO instructions: arm64 branch-with-link to
			# a register (an indirect call), and POWER branch to
			# the link register (the ordinary RETURN, which every
			# function ends with).  The operand tells them apart.
			if (m == "blr" && n < 2)
				next
			if (m ~ /^(call|callq|bl|blr|blx|jal|jalr|bsr|jalrc|bctrl)$/) {
				print "            " line
				next
			}
			# The unconditional branches, per architecture: x86
			# jmp/jmpq, arm64 b and br, riscv j/jr/tail, POWER b
			# and bctr.  Every CONDITIONAL branch has a longer
			# mnemonic (jne, b.eq, beqz, bdnz), so none matches.
			if (m ~ /^(jmp|jmpq|b|br|j|jr|bctr|tail)$/) {
				br = line
				# Direct when the operand is an address; a
				# register or a `*` operand names nothing.
				brind = (n < 2 || a[2] !~ /^(0x)?[0-9a-f]+$/)
			}
		}
		END {
			resolve("")
			exit !seen
		}' "$W/dis" > "$W/bad" || { echo nosym; return; }
	awk 'END { print NR }' "$W/bad"
}

# The archive member holding SYM, then the addresses nm reports for it
# there, for leaves_in's second pass.  Empty when nm does not find it.
sym_place() {
	nm "$1" 2>/dev/null | awk -v sym="$SYM" '
		BEGIN { sub(/^_+/, "", sym) }
		/^[^ \t]+\.o:[ \t]*$/ {
			mem = $1
			sub(/:$/, "", mem)
			next
		}
		{
			name = $NF
			sub(/^_+/, "", name)
			if (name != sym && index(name, sym ".") != 1)
				next
			if ($1 !~ /^[0-9a-f]+$/)
				next
			a = $1
			sub(/^0+/, "", a)
			if (!shown++)
				printf "%s", mem
			printf " %s", (a == "" ? "0" : a)
		}
		END { if (shown) printf "\n" }'
}

fail=0
checked=
nchecked=0

# check_obj OBJ LABEL: read one object, if it holds the handler at all.
check_obj() {
	n=$(leaves_in "$1")
	if [ "$n" = nosym ]; then
		p=$(sym_place "$1")
		[ -n "$p" ] || return 0
		# shellcheck disable=SC2086  # the member, then its addresses
		n=$(leaves_in "$1" $p)
		[ "$n" = nosym ] && return 0
	fi
	nchecked=$((nchecked + 1))
	checked="$checked $2"
	[ "$n" = 0 ] && return 0
	echo "  [rcu_nocall] FAIL: $SYM leaves itself $n time(s) in $2:" >&2
	sort "$W/bad" | uniq -c | sort -rn | head -20 >&2
	fail=1
}

# 1. The static library, which every static consumer links.
check_obj "$A" libxtc.a

# 2. The shared library, which is what actually ships and where the
#    linker could in principle have introduced one.  The real files
#    only: libxtc.so and libxtc.so.MAJOR are symlinks to libxtc.so.FULL,
#    and reading one object three times says nothing extra -- while
#    STOPPING at the first match (which this loop used to do) misses a
#    second real object in the same tree, an ELF .so beside a Mach-O
#    .dylib.
for so in "$B"/libxtc.so.*.*.* "$B"/libxtc.*.*.*.dylib "$B"/libxtc.so \
    "$B"/libxtc.dylib; do
	[ -f "$so" ] || continue
	[ -L "$so" ] && continue
	check_obj "$so" "$(basename "$so")"
done

# 3. Nothing disassembled.  Only two configurations may say so: a target
#    with no fork and so no handler (Windows), and an LTO archive with no
#    shared object, where the tree holds no machine code for anything.
#    Anything else is a property the gate could not read, which is the
#    vacuous pass this arm exists to refuse.
if [ "$nchecked" = 0 ]; then
	if "$OBJDUMP" -h "$A" 2>/dev/null | grep -q 'gnu\.lto'; then
		echo "  [rcu_nocall] SKIP: $A is an LTO archive (IR, no" \
		    "machine code) and no shared object was built"
		exit 0
	fi
	if nm "$A" 2>/dev/null | grep -q "$SYM"; then
		echo "  [rcu_nocall] FAIL: $SYM is in $A but no object in" \
		    "$B could be disassembled" >&2
		exit 1
	fi
	echo "  [rcu_nocall] SKIP: no $SYM in $A or a shared object" \
	    "(no fork on this target?)"
	exit 0
fi

[ "$fail" = 0 ] || exit 1
echo "  [rcu_nocall] OK: $SYM makes no call and no tail branch" \
    "($nchecked object(s):$checked)"
