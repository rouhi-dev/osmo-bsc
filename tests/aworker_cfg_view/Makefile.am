AM_CPPFLAGS = \
	$(all_includes) \
	-I$(top_srcdir)/include \
	$(NULL)

AM_CFLAGS = \
	-Wall \
	-ggdb3 \
	$(LIBOSMOCORE_CFLAGS) \
	$(LIBOSMOGSM_CFLAGS) \
	$(LIBOSMOVTY_CFLAGS) \
	$(LIBOSMOSIGTRAN_CFLAGS) \
	$(COVERAGE_CFLAGS) \
	$(NULL)

AM_LDFLAGS = \
	$(COVERAGE_LDFLAGS) \
	-no-install \
	$(NULL)

EXTRA_DIST = \
	aworker_cfg_view_test.ok \
	$(NULL)

check_PROGRAMS = \
	aworker_cfg_view_test \
	$(NULL)

aworker_cfg_view_test_SOURCES = \
	aworker_cfg_view_test.c \
	$(NULL)

# Only the A-worker library and the Osmocom libraries: the views do not depend on osmo-bsc.
# Part D changes the file right before it is read, through -Wl,--wrap=pread.
aworker_cfg_view_test_LDFLAGS = \
	$(AM_LDFLAGS) \
	-Wl,--wrap=pread \
	$(NULL)

aworker_cfg_view_test_LDADD = \
	$(top_builddir)/src/a-worker/libaworker.la \
	$(LIBOSMOCORE_LIBS) \
	$(LIBOSMOGSM_LIBS) \
	$(LIBOSMOVTY_LIBS) \
	$(LIBOSMOSIGTRAN_LIBS) \
	$(NULL)

.PHONY: update_exp
update_exp:
	$(builddir)/aworker_cfg_view_test > $(srcdir)/aworker_cfg_view_test.ok
