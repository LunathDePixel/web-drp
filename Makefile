SDK_DIR  := sdk/discord_social_sdk
SDK_LIB  := $(SDK_DIR)/lib/release
SDK_HDR  := $(SDK_DIR)/include/discordpp.h
 
CXX      := g++
CXXFLAGS := -std=c++20 -Wall -Wextra -O2 -pthread -I$(SDK_DIR)/include
LDFLAGS  := -L$(SDK_LIB) -Wl,-rpath,'$$ORIGIN/../$(SDK_LIB)'
LDLIBS   := -ldiscord_partner_sdk
 
BINS := daemon/daemon harness/harness
 
.PHONY: all daemon harness clean
all: $(BINS)
 
daemon:  daemon/daemon
harness: harness/harness
 
daemon/daemon:   daemon/daemon.cpp
harness/harness: harness/main.cpp
 
$(BINS): $(SDK_HDR)
	$(CXX) $(CXXFLAGS) $(filter %.cpp,$^) -o $@ $(LDFLAGS) $(LDLIBS)
 
$(SDK_HDR):
	$(error SDK not found at $(SDK_DIR), see section 'Before you start' in README)
 
clean:
	$(RM) $(BINS)
