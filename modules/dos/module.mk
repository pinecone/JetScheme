MODULE_CC += modules/dos/dos.cc
MODULE_CPP += modules/dos/dos.h
MODULE_PRELUDE += modules/dos/dos.ss
MODULE_SOKOL_CC += vendor/sokol/sokol_impl.cc
MODULE_VENDOR_CC += vendor/tinysoundfont/tsf_impl.cpp
MODULE_VENDOR_CC += vendor/ymfm/src/ymfm_adpcm.cpp
MODULE_VENDOR_CC += vendor/ymfm/src/ymfm_opl.cpp
MODULE_VENDOR_CC += vendor/ymfm/src/ymfm_pcm.cpp
MODULE_SOKOL_LIBS := 1
MODULE_INIT += init_dos
MODULE_TESTS += ../modules/dos/tests/sound.ss

DOS_TESTS := keyboard pcm midi
DOS_TARGETS := $(addprefix test-dos-,$(DOS_TESTS))
DOS_TEST_DIR := $(OBJDIR)/modules/dos/tests
MODULE_NATIVE_TESTS += $(DOS_TARGETS)

.PHONY: $(DOS_TARGETS)
$(DOS_TARGETS): test-dos-%: $(DOS_TEST_DIR)/%
	@printf '  TEST  %s\n' '$<'
	$(Q)$<

$(DOS_TEST_DIR)/midi: $(OBJDIR)/vendor/tinysoundfont/tsf_impl.o
$(addprefix $(DOS_TEST_DIR)/,$(DOS_TESTS)): $(DOS_TEST_DIR)/%: $(DOS_TEST_DIR)/%.o | check-deps
	$(Q)$(CXX) $(LDOPT) $^ -o $@

-include $(addprefix $(DOS_TEST_DIR)/,$(addsuffix .d,$(DOS_TESTS)))
