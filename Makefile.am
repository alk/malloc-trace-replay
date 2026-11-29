ACLOCAL_AMFLAGS = -I m4
AUTOMAKE_OPTIONS = subdir-objects

AM_CPPFLAGS = -I$(srcdir)

LD_RUN_PATH = @LD_RUN_PATH@
export LD_RUN_PATH

noinst_PROGRAMS = replay

replay_SOURCES = replayer/replay.cc \
	replayer/thread-contexts.h replayer/thread-contexts.cc \
	common/instruction.h \
	common/fd-input-mapper.h common/fd-input-mapper.cc

noinst_PROGRAMS += postprocess

postprocess_SOURCES = decoder/postprocess.cc \
	decoder/events-serializer.h decoder/events-serializer.cc \
	decoder/id_tree.h common/instruction.h \
	tracing/malloc_trace_encoder.h tracing/altvarint_codec.h \
	base/basictypes.h \
	common/fd-input-mapper.h common/fd-input-mapper.cc \
	common/mem-stream.h common/mem-stream.cc

noinst_PROGRAMS += events_tally

events_tally_SOURCES = tools/events-tally.cc \
	tracing/malloc_trace_encoder.h tracing/altvarint_codec.h \
	base/basictypes.h \
	common/fd-input-mapper.h common/fd-input-mapper.cc \
	common/mem-stream.h common/mem-stream.cc

noinst_PROGRAMS += trace_stats

trace_stats_SOURCES = tools/trace-stats.cc common/instruction.h

# Note, we list whole directories, so that adding or removing files
# there doesn't need updating this.
EXTRA_DIST = scripts experimental tests

# But don't ship test logs from (in-tree) test runs.
dist-hook:
	rm -f $(distdir)/tests/*.log $(distdir)/tests/*.trs

# Runs our tools on golden trace (see tests/golden/).
TESTS = tests/golden-test.sh

# Test harness puts logs next to tests, so in VPATH builds (e.g.
# distcheck) we need tests/ in build dir. Note, absolute path is so
# that VPATH lookup doesn't find source dir's tests/ instead.
$(TEST_LOGS): | $(abs_builddir)/tests
$(abs_builddir)/tests:
	$(MKDIR_P) $@
