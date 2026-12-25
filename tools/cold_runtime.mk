# Compile the runtime units that the DS rarely enters for size.
#
#   include $(SNESDS_ROOT)/tools/cold_runtime.mk
#   $(eval $(call snesds_cold_runtime,OBJECT_PREFIX,FLAGS_VARIABLES[,KEEP_FAST]))
#
# Put both lines after the port's own per-file settings: the flags are appended
# to what each object already has, and the last -m and -O option wins.
# OBJECT_PREFIX is what the port's makefile puts before src/snes/ppu.o, and
# FLAGS_VARIABLES the variables its compile commands use (CFLAGS CXXFLAGS).
# KEEP_FAST names units, as runtime-cold-sources.txt does, that this port runs
# during play. SNESDS_COLD_RUNTIME=0 turns all of it off for a comparison.
#
# The same C is compiled. Functions of these units that a frame does run carry
# SNESRECOMP_HOT_OPTIMIZE in the runtime and stay ARM -O2.
SNESDS_COLD_RUNTIME ?= 1
SNESDS_COLD_LIST := $(SNESDS_ROOT)/runtime-cold-sources.txt
SNESDS_COLD_SOURCES := $(shell cat $(SNESDS_COLD_LIST))
SNESDS_COLD_FLAGS := -mthumb -Os -DSNESDS_COLD_UNIT=1

# The objects of the cold units except $(2), with prefix $(1).
snesds_cold_objects = $(if $(filter 0,$(SNESDS_COLD_RUNTIME)),,$(addprefix $(1),$(addsuffix .o,$(basename \
    $(filter-out $(2),$(SNESDS_COLD_SOURCES))))))

define snesds_cold_runtime
ifneq ($$(filter-out $$(SNESDS_COLD_SOURCES),$(3)),)
$$(error Not in runtime-cold-sources.txt: $$(filter-out $$(SNESDS_COLD_SOURCES),$(3)))
endif
ifneq ($$(strip $$(call snesds_cold_objects,$(1),$(3))),)
$$(foreach v,$(2),$$(eval $$(call snesds_cold_objects,$(1),$(3)): $$(v) += $$$$(SNESDS_COLD_FLAGS)))
$$(call snesds_cold_objects,$(1),$(3)): $$(SNESDS_COLD_LIST) $$(SNESDS_ROOT)/tools/cold_runtime.mk
endif
endef
