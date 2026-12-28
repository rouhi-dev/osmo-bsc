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
	$(LIBOSMOABIS_CFLAGS) \
	$(LIBOSMOSIGTRAN_CFLAGS) \
	$(LIBOSMOMGCPCLIENT_CFLAGS) \
	$(COVERAGE_CFLAGS) \
	$(NULL)

# The state of the A links and of the workers is the test's.
AM_LDFLAGS = \
	$(COVERAGE_LDFLAGS) \
	-no-install \
	-Wl,--wrap=a_reset_conn_ready \
	-Wl,--wrap=aworker_pool_enabled \
	-Wl,--wrap=aworker_pool_cs7_suspect \
	$(NULL)

EXTRA_DIST = \
	msc_select_test.ok \
	$(NULL)

check_PROGRAMS = \
	msc_select_test \
	$(NULL)

msc_select_test_SOURCES = \
	msc_select_test.c \
	$(NULL)

msc_select_test_LDADD = \
	$(top_builddir)/src/osmo-bsc/libbsc.la \
	$(LIBOSMOCORE_LIBS) \
	$(LIBOSMOSIGTRAN_LIBS) \
	$(NULL)

.PHONY: update_exp
update_exp:
	$(builddir)/msc_select_test > $(srcdir)/msc_select_test.ok
