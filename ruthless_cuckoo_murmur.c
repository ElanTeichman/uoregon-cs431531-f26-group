/*

A cuckoo hash table that uses MurmurHash3 to pick two possible nests
for every player, with a hard eviction limit of MAX_EVICTIONS 

Runs three tests and reports the total time of each, measured with
common.c timer (ReadTSC / ElapsedTime):

   1. insert  every generated player
   2. lookup  every generated player
   3. delete  the first num_deletes players

Run:
   ./ruthless_cuckoo_murmur <table_size> <num_keys> <num_deletes> [seed]

serial so far
*/

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <inttypes.h>
#include <time.h>

#include "murmur3.h"   // MurmurHash3_x64_128
#include "common.h"

#define MAX_EVICTIONS 2
#define HASH_SEED     0x9737baacU   // fixed, so a key always hashes the same way



// The player only knows who it is. 8 bytes.
// session_id == 0 is reserved for empty. 

struct playerTag{
   uint64_t session_id;
};

// One nest in the table tracks the player, a value or payload and
// ev_count : how many times the CURRENT tenant has been evicted.
struct slot{
   struct playerTag player;
   uint32_t value;
   uint8_t  ev_count;
};

// An empty slot, used to initialize the table and to clear a slot
static const struct slot EMPTY_SLOT = { {0}, 0, 0 };


// Various counters for the report
uint64_t NUM_INSERTED = 0;
uint64_t NUM_DUPLICATES = 0;
uint64_t NUM_EVICTIONS = 0;
uint64_t NUM_LOST_VIA_CHAIN = 0;  
uint64_t NUM_LOST_VIA_LIFETIME = 0; 
uint64_t NUM_FOUND = 0;
uint64_t NUM_WRONG_VALUE = 0;
uint64_t NUM_SUCC_DELETES = 0;


uint64_t generate_session_id(void){
   uint64_t p1 = (uint64_t)(rand() & 0xFFFF);
   uint64_t p2 = (uint64_t)(rand() & 0xFFFF);
   uint64_t p3 = (uint64_t)(rand() & 0xFFFF);
   uint64_t p4 = (uint64_t)(rand() & 0xFFFF);

   uint64_t id = (p1 << 48) | (p2 << 32) | (p3 << 16) | p4;

   if (id == 0){
      id = 1;   // 0 means empty
   }
   return id;
}


// Use the two hashes computed by MurmurHash3 and seed
// to determine where the player will go in table

void get_nests(uint64_t session_id, uint64_t table_size,
               uint64_t* nest0, uint64_t* nest1){
   uint64_t hashes[2];
   MurmurHash3_x64_128(&session_id, (int)sizeof(session_id), HASH_SEED, hashes);

   *nest0 = hashes[0] % table_size;
   *nest1 = hashes[1] % table_size;

   // Cuckoo needs two different nests.
   if (*nest1 == *nest0){
      *nest1 = (*nest0 + 1) % table_size;
   }
}


// Ruthlessly insert the newcomer such that any
// current tenant is not safe from eviction.

void hash_insert(struct slot* table, uint64_t table_size,
                 struct playerTag player, uint32_t value){

   uint64_t n0, n1;
   get_nests(player.session_id, table_size, &n0, &n1);

   // player is already here, something went wrong 
   if (table[n0].player.session_id == player.session_id ||
       table[n1].player.session_id == player.session_id){
      NUM_DUPLICATES++;
      return;
   }

   NUM_INSERTED++;

   struct slot newcomer;
   newcomer.player = player;
   newcomer.value = value;
   newcomer.ev_count = 0;

   // Case 1: one of the two nests is empty. Found a home! 
   if (table[n0].player.session_id == 0){
      table[n0] = newcomer;
      return;
   }
   if (table[n1].player.session_id == 0){
      table[n1] = newcomer;
      return;
   }

   // Case 2: both nests are full. Evict the least evicted tenant
   uint64_t from = n0;
   if (table[n1].ev_count < table[n0].ev_count){
      from = n1;
   }

   struct slot ev_tenant = table[from]; // the tenant we kick out
   table[from] = newcomer;   // the newcomer takes its place
   ev_tenant.ev_count++;
   NUM_EVICTIONS++;
   int displaced = 1;       // tenants this insert has pushed out so far

   // The evicted tenant tries its OTHER nest; repeat to limit or empty nest

   while (1){

      // Limit 1: this tenant has now been evicted too many times in its life.
      if (ev_tenant.ev_count > MAX_EVICTIONS){
         NUM_LOST_VIA_LIFETIME++;
         return;
      }

      uint64_t a, b;
      get_nests(ev_tenant.player.session_id, table_size, &a, &b);
      uint64_t to = (from == a) ? b : a;   // the nest it was NOT in

      if (table[to].player.session_id == 0){
         table[to] = ev_tenant;                // found a home
         return;
      }

      // Limit 2: this insert already pushed out MAX_EVICTIONS tenants.
      if (displaced >= MAX_EVICTIONS){
         NUM_LOST_VIA_CHAIN++;
         return;
      }

      // Swap/recursion: evicted tenant moves in, the tenant there becomes the new carry over.
      struct slot next = table[to];
      table[to] = ev_tenant;
      next.ev_count++;
      NUM_EVICTIONS++;
      displaced++;

      ev_tenant = next;
      from  = to; // new carry over came from to...
   }
}


// Lookup: check both nests. Returns 1 if found and write the value to value_out

int hash_lookup(struct slot* table, uint64_t table_size,
                uint64_t session_id, uint32_t* value_out){
   uint64_t n0, n1;
   get_nests(session_id, table_size, &n0, &n1);

   if (table[n0].player.session_id == session_id){
      *value_out = table[n0].value;
      return 1;
   }
   if (table[n1].player.session_id == session_id){
      *value_out = table[n1].value;
      return 1;
   }
   return 0;
}


// Delete: check both nests, clear the slot it's in.
// Returns 0 if delete doesnt find player...

int hash_delete(struct slot* table, uint64_t table_size, uint64_t session_id){
   uint64_t n0, n1;
   get_nests(session_id, table_size, &n0, &n1);

   if (table[n0].player.session_id == session_id){
      table[n0] = EMPTY_SLOT;
      return 1;
   }
   if (table[n1].player.session_id == session_id){
      table[n1] = EMPTY_SLOT;
      return 1;
   }
   return 0;
}



int main(int argc, char* argv[]){

   if (argc < 4 || argc > 5){
      printf("Usage: %s <table_size> <num_keys> <num_deletes> [seed]\n", argv[0]);
      return 1;
   }

   long table_size_in = atol(argv[1]);
   long num_keys      = atol(argv[2]);
   long num_deletes   = atol(argv[3]);
   unsigned int seed  = (argc == 5) ? (unsigned int)atoi(argv[4])
                                    : (unsigned int)time(NULL);

   if (table_size_in < 2 || num_keys <= 0 || num_deletes < 0){
      printf("Error: table_size must be at least 2, num_keys greater than zero, "
             "num_deletes not negative\n");
      return 1;
   }
   if (num_deletes > num_keys){
      printf("num_deletes > num_keys, deleting %ld instead\n", num_keys);
      num_deletes = num_keys;
   }
   uint64_t table_size = (uint64_t)table_size_in;

   srand(seed);

   // players to insert
   struct playerTag* players = malloc((size_t)num_keys * sizeof(struct playerTag));
   if (players == NULL){
      printf("allocation error while creating player array\n");
      return 1;
   }
   for (long i = 0; i < num_keys; i++){
      players[i].session_id = generate_session_id();
   }

   // the table, every slot set to empty
   struct slot* table = malloc((size_t)table_size * sizeof(struct slot));
   if (table == NULL){
      printf("allocation error while creating hash table\n");
      free(players);
      return 1;
   }
   for (uint64_t i = 0; i < table_size; i++){
      table[i] = EMPTY_SLOT;
   }

   InitTSC();

   uint64_t start, end;

   // test 1: insert
   start = ReadTSC();
   for (long i = 0; i < num_keys; i++){
      hash_insert(table, table_size, players[i], (uint32_t)i);
   }
   end = ReadTSC();
   double insert_time = ElapsedTime(end - start);

   // test 2: lookup 
   start = ReadTSC();
   for (long i = 0; i < num_keys; i++){
      uint32_t value;
      if (hash_lookup(table, table_size, players[i].session_id, &value)){
         NUM_FOUND++;
         if (value != (uint32_t)i){
            NUM_WRONG_VALUE++;
         }
      }
   }
   end = ReadTSC();
   double lookup_time = ElapsedTime(end - start);

   // test 3: delete
   start = ReadTSC();
   for (long i = 0; i < num_deletes; i++){
      NUM_SUCC_DELETES += hash_delete(table, table_size, players[i].session_id);
   }
   end = ReadTSC();
   double delete_time = ElapsedTime(end - start);

   // reporting 

   uint64_t lost = NUM_LOST_VIA_CHAIN + NUM_LOST_VIA_LIFETIME;
   uint64_t occupied = 0;
   for (uint64_t i = 0; i < table_size; i++){
      if (table[i].player.session_id != 0){
         occupied++;
      }
   }

   printf("table_size %" PRIu64 ", num_keys %ld, num_deletes %ld, seed %u, MAX_EVICTIONS %d\n",
          table_size, num_keys, num_deletes, seed, MAX_EVICTIONS);
   printf("Insert time: %f s\n", insert_time);
   printf("Lookup time: %f s\n", lookup_time);
   printf("Delete time: %f s\n", delete_time);
   printf("\n");
   printf("inserted %" PRIu64 ", duplicates %" PRIu64 ", evictions %" PRIu64 "\n",
          NUM_INSERTED, NUM_DUPLICATES, NUM_EVICTIONS);
   printf("lost %" PRIu64 " (%.2f%%): chain limit %" PRIu64 ", lifetime limit %" PRIu64 "\n",
          lost, 100.0 * (double)lost / (double)num_keys, NUM_LOST_VIA_CHAIN, NUM_LOST_VIA_LIFETIME);
   printf("found %" PRIu64 " of %ld (wrong value %" PRIu64 ")\n",
          NUM_FOUND, num_keys, NUM_WRONG_VALUE);
   printf("deleted %" PRIu64 " of %ld\n", NUM_SUCC_DELETES, num_deletes);
   printf("occupied after deletes %" PRIu64 " (load %.3f)\n",
          occupied, (double)occupied / (double)table_size);

   uint64_t expected = NUM_INSERTED - lost - NUM_SUCC_DELETES;
   printf("check occupied == inserted - lost - deleted: %s\n",
          occupied == expected ? "OK" : "BROKEN");

   free(players);
   free(table);

   return 0;

}
