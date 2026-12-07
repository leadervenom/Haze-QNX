# Top-level Makefile: builds every program.
#   make                         debug build for x86_64 (the VMware VM)
#   make BUILD_PROFILE=release
#   make broker                  build one program
#   make clean
# PLATFORM / BUILD_PROFILE given here are passed down to each sub-make.

PROJECTS = broker sensor telemetry faultinject tools/broker_ping

.PHONY: all clean rebuild $(PROJECTS)

all: $(PROJECTS)

$(PROJECTS):
	$(MAKE) -C $@ all

clean:
	$(foreach p,$(PROJECTS),$(MAKE) -C $(p) clean &&) true

rebuild: clean all
