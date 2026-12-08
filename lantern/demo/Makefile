# SPDX-License-Identifier: 0BSD OR CC0-1.0
# Lantern: static reliable-channel library for FreePascal.
# Builds the smoke test and the lanterngen IDL tool. Pure FreePascal, no
# external dependencies; the same recipe works on Linux, macOS, and Windows
# with fpc on PATH.

FPC      ?= fpc
BUILD    := build
FPCFLAGS := -Mobjfpc -O2 -Fusrc -FU$(BUILD)

.PHONY: all check gen check-proto clean

all: $(BUILD)/smoke $(BUILD)/lanterngen

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/smoke: examples/smoke.pas src/*.pas | $(BUILD)
	$(FPC) $(FPCFLAGS) examples/smoke.pas -o$(BUILD)/smoke

$(BUILD)/lanterngen: tools/lanterngen.pas | $(BUILD)
	$(FPC) $(FPCFLAGS) tools/lanterngen.pas -o$(BUILD)/lanterngen

# Run the sanity test.
check: $(BUILD)/smoke
	$(BUILD)/smoke

# Compile the example schema to a FreePascal unit.
gen: $(BUILD)/lanterngen
	$(BUILD)/lanterngen examples/game.pidl -o examples/GameProto.pas
	@echo "--- examples/GameProto.pas ---"
	@cat examples/GameProto.pas

# Generate the unit, then round-trip its messages through Encode/Decode.
check-proto: $(BUILD)/lanterngen examples/protocheck.pas src/lanternwire.pas | $(BUILD)
	$(BUILD)/lanterngen examples/game.pidl -o examples/GameProto.pas
	$(FPC) $(FPCFLAGS) -Fuexamples examples/protocheck.pas -o$(BUILD)/protocheck
	$(BUILD)/protocheck

clean:
	rm -rf $(BUILD) examples/GameProto.pas
