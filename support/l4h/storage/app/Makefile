# SPDX-License-Identifier: BSD-3-Clause

UK_ROOT ?= $(realpath $(CURDIR)/../../../..)
UK_LIBS ?=
LIBS := $(UK_LIBS)

.PHONY: all

all:
	@$(MAKE) -C $(UK_ROOT) A=$(CURDIR) L=$(LIBS)

$(MAKECMDGOALS):
	@$(MAKE) -C $(UK_ROOT) A=$(CURDIR) L=$(LIBS) $@
