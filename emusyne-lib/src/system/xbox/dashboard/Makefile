# Emusyne's Xbox dashboard (main.c), built with nxdk (https://github.com/XboxDev/nxdk) into
# xboxdash.xbe, which the build embeds (emusyne-lib/CMakeLists.txt) and a new machine puts on C:.
# Rebuild: NXDK_DIR=<nxdk> PATH=$NXDK_DIR/bin:<llvm>/bin:$PATH make, then copy bin/default.xbe to
# xboxdash.xbe. The XBE carries nxdk's runtime: MIT, CC0-1.0 (PDCLib), and Apache-2.0 with the LLVM
# exception (compiler-rt builtins).
XBE_TITLE = Emusyne\ Dashboard
SRCS = $(CURDIR)/main.c
NXDK_DIR ?= $(HOME)/dev/external/nxdk
# Build-machine paths stay out of the XBE: nxdk's asserts carry __FILE__. Build from a clean nxdk, since
# its library objects keep the paths they were compiled with.
CFLAGS += -ffile-prefix-map=$(NXDK_DIR)=nxdk -ffile-prefix-map=$(CURDIR)=dashboard
CXXFLAGS += -ffile-prefix-map=$(NXDK_DIR)=nxdk -ffile-prefix-map=$(CURDIR)=dashboard

include $(NXDK_DIR)/Makefile
