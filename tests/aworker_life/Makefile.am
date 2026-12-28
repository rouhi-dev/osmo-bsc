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
	aworker_life_test.ok \
	$(NULL)

check_PROGRAMS = \
	aworker_life_test \
	$(NULL)

aworker_life_test_SOURCES = \
	aworker_life_test.c \
	$(NULL)

# Link-time seams of the test (see the comment at the top of aworker_life_test.c). Per-target LDFLAGS replace
# AM_LDFLAGS, so repeat them.
aworker_life_test_LDFLAGS = \
	$(AM_LDFLAGS) \
	-Wl,--wrap=waitpid \
	-Wl,--wrap=prctl \
	-Wl,--wrap=fork \
	-Wl,--wrap=memfd_create \
	$(NULL)

aworker_life_test_LDADD = \
	$(top_builddir)/src/a-worker/libaworker.la \
	$(LIBOSMOCORE_LIBS) \
	$(LIBOSMOGSM_LIBS) \
	$(LIBOSMOVTY_LIBS) \
	$(LIBOSMOSIGTRAN_LIBS) \
	$(NULL)

.PHONY: update_exp
update_exp:
	$(builddir)/aworker_life_test > $(srcdir)/aworker_life_test.ok
