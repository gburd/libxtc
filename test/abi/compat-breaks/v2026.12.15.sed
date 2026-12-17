# test/abi/compat-breaks/v2026.12.15.sed -- the checks scripts/compat-check.sh
# cuts from v2026.12.15's consumer (test/abi/test_abi_sized.c at that tag).
#
# Copyright (c) 2026, The XTC Project
# Use of this source code is governed by the ISC License.
#
# Each "# break:" line names one documented break, and compat-check
# prints it.  A break may be cut here only because it falls between two
# development releases before 3.0.0, the first LTS release of the 3 line
# (docs/abi-stability.md, "Breaks between development releases before
# 3.0.0"), and docs/upgrading-3.0.md, "Changed since 2026.12.15", names
# it.  This file applies only while v2026.12.15 is compat-check's base;
# delete it once a later release is.
#
# break: xtc_lrlock_create takes (data_size, opts, out)
#
# Commit 3445dd48 ("lrlock: xtc_lrlock_create takes the data size first,
# the options after") changed the signature under the same name.  The
# 2026.12.15 consumer calls the two-argument xtc_lrlock_create(&o, &lr),
# with data_size in the options, three times, so each call hands the
# library under test its arguments in the wrong places.  Cut the
# consumer's lrlock block, from its comment to the end of g6_locks(): the
# create from an opts that ends at data_size and the read through the
# lock it made, and the two creates refused for a size that stops inside
# data_size or is 0.  The lockmgr checks before it still run.
/^[[:space:]]*\/\* lrlock opts ending at data_size:/,/^}$/{
	/^}$/!d
}
