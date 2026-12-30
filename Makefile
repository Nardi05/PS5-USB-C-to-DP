PS5_PAYLOAD_SDK ?= $(HOME)/ps5-payload-sdk
PS5_CXX := $(PS5_PAYLOAD_SDK)/bin/prospero-clang++
CXXFLAGS := -std=c++20 -O2 -Wall -Wextra -Werror -fno-exceptions -fno-rtti -Isrc
ELF := build/ps5-usbc-dp.elf
DIAG_ELF := build/ps5-usbc-dp-diag.elf
SOURCES := src/main.cpp \
	src/types.cpp \
	src/config/device_configuration.cpp \
	src/config/xr_profiles.cpp \
	src/controller/usb_c_controller.cpp \
	src/display/display_session.cpp \
	src/hardware/ps5.cpp
HEADERS := $(shell find src -name '*.hpp')

.PHONY: all diagnostic clean
all: $(ELF) $(DIAG_ELF)

diagnostic: $(DIAG_ELF)

$(ELF): $(SOURCES) $(HEADERS) Makefile | build
	@test -x "$(PS5_CXX)" || { echo "Set PS5_PAYLOAD_SDK to the installed PS5 payload SDK directory."; exit 1; }
	# Keep the SDK's 16-byte build ID, derived from the contents instead of a random UUID.
	"$(PS5_CXX)" $(CPPFLAGS) $(CXXFLAGS) $(LDFLAGS) -Wl,--build-id=md5 $(SOURCES) -o $@ -lSceVideoOut

$(DIAG_ELF): $(SOURCES) $(HEADERS) Makefile | build
	@test -x "$(PS5_CXX)" || { echo "Set PS5_PAYLOAD_SDK to the installed PS5 payload SDK directory."; exit 1; }
	"$(PS5_CXX)" $(CPPFLAGS) $(CXXFLAGS) -DPS5_USBC_DIAGNOSTIC_ONLY=1 $(LDFLAGS) -Wl,--build-id=md5 $(SOURCES) -o $@ -lSceVideoOut

build:
	mkdir -p build

clean:
	rm -f $(ELF) $(DIAG_ELF)
