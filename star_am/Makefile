MODULES = star_am
EXTENSION = star_am
DATA = star_am--1.0.sql

# Each function starts at a 64-byte boundary. Without it the scan speed changed
# by up to 13% when code was added in another place of the file.
PG_CFLAGS = -falign-functions=64

PG_CONFIG ?= pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
