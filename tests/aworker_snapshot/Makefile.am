AM_CPPFLAGS = \
	$(all_includes) \
	-I$(top_srcdir)/include \
	$(NULL)

AM_CFLAGS = \
	-Wall \
	-ggdb3 \
	$(LIBOSMOCORE_CFLAGS) \
	$(COVERAGE_CFLAGS) \
	$(NULL)

AM_LDFLAGS = \
	$(COVERAGE_LDFLAGS) \
	-no-install \
	$(NULL)

EXTRA_DIST = \
	aworker_snapshot_test.ok \
	$(NULL)

check_PROGRAMS = \
	aworker_snapshot_test \
	$(NULL)

# The snapshot module as libaworker has it (memfd_create() of the C library when configure found it). Failures of
# memfd_create() can be made to fail through -Wl,--wrap (see the test).
aworker_snapshot_test_SOURCES = \
	aworker_snapshot_test.c \
	$(NULL)

aworker_snapshot_test_LDFLAGS = \
	$(AM_LDFLAGS) \
	-Wl,--wrap=memfd_create \
	$(NULL)

# Only the A-worker library (and what it needs): no osmo-bsc code.
aworker_snapshot_test_LDADD = \
	$(top_builddir)/src/a-worker/libaworker.la \
	$(LIBOSMOCORE_LIBS) \
	$(NULL)

.PHONY: update_exp
update_exp:
	$(builddir)/aworker_snapshot_test > $(srcdir)/aworker_snapshot_test.ok
