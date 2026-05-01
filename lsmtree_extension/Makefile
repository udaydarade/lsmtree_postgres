MODULE_big = lsmtree
OBJS = lsmtree.o lsmutils.o lsminsert.o lsmscan.o lsmcompact.o lsmbloom.o lsmbgworker.o

# Extension name and version
EXTENSION = lsmtree
DATA = lsmtree--1.0.sql

PG_CONFIG = pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)

# Copy source files from the main tree
lsmtree.c: ../postgres/src/backend/access/lsmtree/lsmtree.c
	cp $< $@

lsmutils.c: ../postgres/src/backend/access/lsmtree/lsmutils.c
	cp $< $@

lsminsert.c: ../postgres/src/backend/access/lsmtree/lsminsert.c
	cp $< $@

lsmscan.c: ../postgres/src/backend/access/lsmtree/lsmscan.c
	cp $< $@

lsmcompact.c: ../postgres/src/backend/access/lsmtree/lsmcompact.c
	cp $< $@

lsmbloom.c: ../postgres/src/backend/access/lsmtree/lsmbloom.c
	cp $< $@

lsmbgworker.c: ../postgres/src/backend/access/lsmtree/lsmbgworker.c
	cp $< $@

lsmtree--1.0.sql: ../postgres/src/backend/access/lsmtree/lsm--1.0.sql
	cp $< $@

clean:
	rm -f *.c $(EXTENSION)--1.0.sql *.sql.in *.sql
