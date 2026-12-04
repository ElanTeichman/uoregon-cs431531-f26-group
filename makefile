# Builds the 4 ruthless and 4 redundant game programs.
#
#   make          build all 8
#   make clean    remove the programs and object files
#
# _murmur MurmurHash3 get_nests (needs murmur3.o)
# _mod    PRIME / SECOND_PRIME get_nests

CC     = gcc
CFLAGS = -O2 -Wall -Wextra

MURMUR_PROGS = ruthless_deathmatch_murmur ruthless_mmo_murmur \
               redundant_deathmatch_murmur redundant_mmo_murmur

MOD_PROGS    = ruthless_deathmatch_mod ruthless_mmo_mod \
               redundant_deathmatch_mod redundant_mmo_mod

PROGS = $(MURMUR_PROGS) $(MOD_PROGS)

.PHONY: all clean

all: $(PROGS)

# programs that use MurmurHash3
$(MURMUR_PROGS): %: %.o common.o murmur3.o
	$(CC) $(CFLAGS) $^ -o $@

# programs that use the two primes
$(MOD_PROGS): %: %.o common.o
	$(CC) $(CFLAGS) $^ -o $@

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

common.o: common.c common.h

# third-party file: built on its own, without our warning flags
murmur3.o: murmur3.c murmur3.h
	$(CC) -O2 -c murmur3.c -o $@

clean:
	rm -f $(PROGS) *.o
