# Builds the 6 parallel cuckoo programs.
#
#   make          build all 6
#   make clean    remove the programs and object files
#
# parallel_cuckoo_*          plain omp_lock_t stripe locks
# aligned_parallel_cuckoo_*  each lock padded to its own 64-byte cache line
# *massive*                  the mmo with sizes set when compiling
#                            (scaling.srun builds these itself with its own sizes)

CC     = gcc
CFLAGS = -O2 -Wall -Wextra -fopenmp

PROGS = parallel_cuckoo_deathmatch aligned_parallel_cuckoo_deathmatch \
        parallel_cuckoo_mmo aligned_parallel_cuckoo_mmo \
        massive_parallel_cuckoo_mmo aligned_massive_parallel_cuckoo_mmo

.PHONY: all clean

all: $(PROGS)

$(PROGS): %: %.o common.o murmur3.o
	$(CC) $(CFLAGS) $^ -o $@ -lm

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

common.o: common.c common.h

# third-party file: built on its own, without our warning flags
murmur3.o: murmur3.c murmur3.h
	$(CC) -O2 -c murmur3.c -o $@

clean:
	rm -f $(PROGS) *.o
