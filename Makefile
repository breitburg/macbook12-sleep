KVER ?= $(shell uname -r)
KERNELRELEASE ?= $(KVER)
KDIR ?= /lib/modules/$(KERNELRELEASE)/build
CC ?= cc

.PHONY: all modules tools clean check

all: modules tools

modules:
	$(MAKE) -C "$(KDIR)" M="$(CURDIR)" modules

tools: tools/swap_offset

tools/swap_offset: tools/swap_offset.c
	$(CC) -O2 -Wall -Wextra -Werror -o $@ $<

clean:
	$(MAKE) -C "$(KDIR)" M="$(CURDIR)" clean
	rm -f tools/swap_offset

SHELL_SCRIPTS := \
	userspace/setup-hibernation \
	userspace/macbook12-sleep.hook \
	userspace/hook.local.sway-clamshell \
	install.sh \
	uninstall.sh \
	status.sh

check: tools
	sh -n AKMBUILD
	if command -v shellcheck >/dev/null 2>&1; then \
		shellcheck -s sh $(SHELL_SCRIPTS); \
	else \
		for f in $(SHELL_SCRIPTS); do sh -n "$$f" || exit 1; done; \
	fi
