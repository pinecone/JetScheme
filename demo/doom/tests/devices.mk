INTEGRATION_TESTS += test-doom-devices
DEVICE_DIR := $(OBJDIR)/demo/doom/tests
DEVICE_OBJ := $(addprefix $(DEVICE_DIR)/,main.o devices.o midi.o sokol.o)
$(DEVICE_OBJ): $(OPCODES_GEN_H) | check-deps
$(DEVICE_DIR)/sokol.o: CXXFLAGS := $(VENDOR_CXXFLAGS)

# Only the headless executable registers the simulated audio driver.
TEST_MODULES_H := $(DEVICE_DIR)/modules.h
$(TEST_MODULES_H): MODULE_INIT += init_devices
$(TEST_MODULES_H): | $(DEVICE_DIR)
$(DEVICE_DIR):
	$(Q)mkdir -p $@

$(DEVICE_DIR)/main.o: src/main.cc Makefile demo/doom/tests/devices.mk $(TEST_MODULES_H) $(PRELUDE_H)
	$(Q)$(CXX) -I$(DEVICE_DIR) $(CXXFLAGS) -MMD -MP -c -o $@ $<

.PHONY: test-doom-devices
test-doom-devices: $(DEVICE_DIR)/jet
	$(Q)$< run demo/doom/tests/devices.ss demo/doom

$(DEVICE_DIR)/jet: $(DEVICE_OBJ) $(filter-out $(SOKOL_OBJ) $(OBJDIR)/src/main.o,$(ALL_OBJ))
	$(Q)$(CXX) $(LDOPT) -o $@ $^

-include $(DEVICE_OBJ:.o=.d)
