/*

A demonstration of murmurhash3 hash function used in 
a cuckoo hash algorithm.

Creates a playerTag array of size num_keys in parallel , populates the array with 
session IDs, uses hash_insert to migrate keys to the hash table. 

Hash_insert uses calc_hash and mod_hash to 
define where the key value goes in the table. 

Has eviction limitation...

*/

#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <stdint.h>
#include <inttypes.h>
#include <omp.h>

#include "murmur3.c"
#include "murmur3.h"

unsigned int PRIME = 88883;
unsigned int SECOND_PRIME = 67000009;
 
int NUM_LOST_PLAYERS = 0;
int NUM_COLLISIONS = 0;

int MAX_EVICTIONS = 2;

int NUM_SUCC_DELETIONS = 0;


uint64_t generate_session_id(void){

   // create 16 bit building blocks
   // necessary since rand() produces up to 31 bits (Google AI)
   uint64_t p1 = (uint64_t)(rand() & 0xFFFF);
   uint64_t p2 = (uint64_t)(rand() & 0xFFFF);
   uint64_t p3 = (uint64_t)(rand() & 0xFFFF);
   uint64_t p4 = (uint64_t)(rand() & 0xFFFF);

   // stitch the 16-bit chunks into one 64 bit session ID
   // p1 is the most significant block and p4 the least.
   uint64_t id = (p1 << 48) | (p2 << 32) | (p3 << 16) | p4; 

   // no more negative integers (uint64_t) so -1 will wrap around
   // to 0xFFFFFFFFFFFFFFFF. Since -1 is now a valid value, we tell 
   // generator to forbid 0, reserving 0 as the marker for an empty slot. 
   if (id == 0) id = 1;

   return id;
}


/*

void MurmurHash3_x64_128 ( const void * key, const int len,
                            uint32_t seed, void * out )

      One more consideration: using both halves of MurmurHash3

      MurmurHash3 x64_128 produces two 64-bit outputs:

hash[0]
hash[1]

      Since cuckoo hashing often uses two candidate bucket locations,
      this is worth investigating.

   
*/

void calc_hash(struct playerTag player, int table_size, uint32_t seed){
   // allocate a little array for the hashes returned by MurmurHash3_x64_128
   uint64_t hashes[2]; 
   MurmurHash3_x64_128(&player.session_id, 
                       sizeof(player.session_id,
                       seed, hashes); 
   if (player.ev_count == 0){
      return hashes[0];
   } else {
      return hashes[1];
   }
}

void hash_insert(struct playerTag* hash_table, int table_size, struct playerTag player){
   uint64_t index = calc_hash(player.session_id, table_size);
   // grab address of current hash slot tenant
   struct playerTag* tenant = &hash_table[index];

   // if slot is occupied
   if ((tenant->session_id != 0) & (tenant->ev_count < MAX_EVICTIONS)){
      printf("Collision! Evicting tenant %" PRIu64 " for %" PRIu64 " at index %d\n", 
              tenant->session_id, player.session_id, index);
      
      // update eviction count for the egg we finna push out
      tenant.ev_count++;
      // call recursively; replaced eviction chain with a hard limit
      hash_insert(hash_table, table_size, tenant);
      NUM_COLLISIONS += 1;
   } else if ((tenant->session_id != 0) & (tenant->ev_count >= MAX_EVICTIONS)){ 
      printf("Collision! Evicting tenant %" PRIu64 " for %"PRIu64 " at index %d\n", 
                   tenant.session_id, player.session_id, index);
      printf("Current tenant has nowhere to go this holiday season, please build more homes!\n");

      NUM_LOST_PLAYERS++;
  
   }
   else {
      printf("Empty slot at %d. Inserting %" PRIu64 "\n", index, key);
   }

   // Actual storage executed here
   hash_table[index] = player;

}

void hash_delete(struct playerTag* hash_table, int table_size, struct playerTag player) {
   unsigned int index = calc_hash(player.session_id, table_size);
   struct playerTag* tenant = &hash_table[index];

   if (tenant->session_id == player.session_id){
      tenant->session_id = (uint64_t)0;
      printf("Deleted key %" PRIu64 " from index %d\n", tenant.session_id, index);
      NUM_SUCC_DELETIONS += 1;
   } else if (tenant->session_id == 0){
      printf("Delete failed: index %d is empty\n", index);
   } else {
      printf("Delete failed: a different key was found in index %d\n", index);
   }

}

int main(int argc, char* argv[]){

   if (argc <= 3 | argc > 6){
      printf("Error: Illegal arguments\n");
      printf("Usage: mod-hash <table_size>, <num_keys>, <num_deletes>\n"
            "Optional: <prime>, <second_prime>\n");
      return 1; 

   /*
   } else if (argc > 4) {
      PRIME = (unsigned int)atoi(argv[4]);
      SECOND_PRIME = (unsigned int)atoi(argv[5]);
   }

   I could use this to make a third and fourth slot 
   with a function like mod_hash

   */

   int table_size = atoi(argv[1]);
   int num_keys = atoi(argv[2]);
   int num_deletes = atoi(argv[3]);

 
   if (table_size <= 0 || num_keys <= 0 || num_deletes < 0){
      printf("Error: Both table size and number of keys must be greater than" 
              "zero and number of deletes must not be negative\n");
      return 1;
   }
   
   if (num_deletes > num_keys){
      printf("Delete fewer keys than num_keys");
      num_deletes = num_keys;
   }

   // Use time to create a "random" number generator
   
   srand((unsigned int)time(NULL));

   // allocate memory for key array
   printf("Allocated %d spaces for keys in key array\n", num_keys);

   // Allocate/initialize empty hash table
   struct playerTag* hash_table = malloc(table_size * sizeof(struct playerTag));
   if (hash_table == NULL){
      printf("Memory allocation error while creating hash table\n");
      return 1;
   }
   printf("Allocated %d spaces for hash table\n", table_size);
   
   for (int i = 0; i < table_size; i++){
      hash_table[i].session_id = (uint64_t)0; 
      hash_table[i].ev_count = 0;
   }

   printf("Initialized hash table\n\n");

}
/*
void MurmurHash3_x64_128 ( const void * key, const int len,
                            const uint32_t seed, void * out )
{
   const uint8_t * data = (const uint8_t*)key;
   const int nblocks = len / 16;
   int i;
 
   uint64_t h1 = seed;
   uint64_t h2 = seed;
 
   uint64_t c1 = BIG_CONSTANT(0x87c37b91114253d5);
   uint64_t c2 = BIG_CONSTANT(0x4cf5ad432745937f);
 
   //----------
   // body
 
   const uint64_t * blocks = (const uint64_t *)(data);
 
   for(i = 0; i < nblocks; i++)
   {
     uint64_t k1 = getblock(blocks,i*2+0);
     uint64_t k2 = getblock(blocks,i*2+1);
 
     k1 *= c1; k1  = ROTL64(k1,31); k1 *= c2; h1 ^= k1;
 
     h1 = ROTL64(h1,27); h1 += h2; h1 = h1*5+0x52dce729;
 
     k2 *= c2; k2  = ROTL64(k2,33); k2 *= c1; h2 ^= k2;
 
     h2 = ROTL64(h2,31); h2 += h1; h2 = h2*5+0x38495ab5;
   }
 
   //----------
   // tail
 
   const uint8_t * tail = (const uint8_t*)(data + nblocks*16);
 
   uint64_t k1 = 0;
   uint64_t k2 = 0;
 
   switch(len & 15)
   {
   case 15: k2 ^= (uint64_t)(tail[14]) << 48;
   case 14: k2 ^= (uint64_t)(tail[13]) << 40;
   case 13: k2 ^= (uint64_t)(tail[12]) << 32;
   case 12: k2 ^= (uint64_t)(tail[11]) << 24;
   case 11: k2 ^= (uint64_t)(tail[10]) << 16;
   case 10: k2 ^= (uint64_t)(tail[ 9]) << 8;
   case  9: k2 ^= (uint64_t)(tail[ 8]) << 0;
            k2 *= c2; k2  = ROTL64(k2,33); k2 *= c1; h2 ^= k2;
 
  case  8: k1 ^= (uint64_t)(tail[ 7]) << 56;
   case  7: k1 ^= (uint64_t)(tail[ 6]) << 48;
   case  6: k1 ^= (uint64_t)(tail[ 5]) << 40;
   case  5: k1 ^= (uint64_t)(tail[ 4]) << 32;
   case  4: k1 ^= (uint64_t)(tail[ 3]) << 24;
   case  3: k1 ^= (uint64_t)(tail[ 2]) << 16;
   case  2: k1 ^= (uint64_t)(tail[ 1]) << 8;
   case  1: k1 ^= (uint64_t)(tail[ 0]) << 0;
            k1 *= c1; k1  = ROTL64(k1,31); k1 *= c2; h1 ^= k1;
   };
 
   //----------
   // finalization
 
   h1 ^= len; h2 ^= len;
 
   h1 += h2;
   h2 += h1;
 
   h1 = fmix64(h1);
   h2 = fmix64(h2);
 
   h1 += h2;
   h2 += h1;
 
   ((uint64_t*)out)[0] = h1;
   ((uint64_t*)out)[1] = h2;
 }
*/
