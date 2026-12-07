/*

hybrid_deathmatch_p.c

Ruthless cuckoo (MurmurHash3 get_nests, a newcomer always evicts when both
nests are full, MAX_EVICTIONS on the chain and on each tenant's lifetime)
plus the redundant array from redundant_deathmatch_murmur.c.

In ruthless, the two limits threw a player away. Here the player who
would have been lost goes into the redundant array instead. Lookup and
delete check the two nests and scan the array.

Split the array into locked sections

*/

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <inttypes.h>
#include <time.h>
#include <omp.h>


#include "murmur3.h"   // MurmurHash3_x64_128
#include "common.h"

#define MAX_EVICTIONS 2
#define HASH_SEED     0x9737baacU   // fixed, so a key always hashes the same way

// The player only knows who it is. 8 bytes.
// session_id == 0 is reserved for empty. 

struct playerTag{
   uint64_t session_id;
};

// A nest in the table tracks the player, a value or payload or index
// and ev_count : how many times the CURRENT tenant has been evicted.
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
uint64_t NUM_ARRAY_VIA_CHAIN = 0;     // chain limit hit: tenant sent to the array
uint64_t NUM_ARRAY_VIA_LIFETIME = 0;  // lifetime limit hit: tenant sent to the array
uint64_t NUM_FOUND = 0;
uint64_t NUM_WRONG_VALUE = 0;
uint64_t NUM_SUCC_DELETES = 0;



// The redundant array. A player is in one of its
// two nests OR here. Connected players never exceed MAX_PLAYERS, so the
// array never needs more room than that.
#define ARRAY_CAP 32 

struct slot redundant[ARRAY_CAP];
int num_redundant = 0;

uint64_t NUM_ARRAY_INSERTS = 0;   // players sent to the array
uint64_t NUM_LOST = 0;   // array is full not accepting newcomers 
uint64_t NUM_ARRAY_HITS = 0;   // lookups answered by the array
int PEAK_REDUNDANT     = 0;   // most players in the array at once

// simulate work done by the game server to 
// use address tuple or whatever the game dev
// uses as seed to generate player session id's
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

/* --- locking --- */

// keep it small for deathmatch table 
#define NUM_STRIPES 16 // number of locks/table segments
#define SLOTS_PER_STRIPE 4

omp_lock_t array_lock;

omp_lock_t stripes[NUM_STRIPES];

void init_locks(void){
   for (int i = 0; i < NUM_STRIPES; i++){
      omp_init_lock(&stripes[i]);
   }
   omp_init_lock(&array_lock);
}

// find stripe of a slot index (player session id -> get_nests() -> slot index)
int stripe_of(uint64_t slot_index){
   return (int)((slot_index / SLOTS_PER_STRIPE) % NUM_STRIPES);
}

void destroy_locks(void){
   for (int i = 0; i < NUM_STRIPES; i++){
      omp_destroy_lock(&stripes[i]);
   }
   omp_destroy_lock(&array_lock);
}

// lock a portion of the table
void lock_stripe_of(uint64_t slot){
   omp_set_lock(&stripes[stripe_of(slot)]);
}

// unlock a portion of the table
void unlock_stripe_of(uint64_t slot){
   omp_unset_lock(&stripes[stripe_of(slot)]);
}


/* ---- the redundant array tasks ---- */

// Append to the end of the array.
void array_insert(struct slot newcomer){
   omp_set_lock(&array_lock);
   if (num_redundant == ARRAY_CAP){ // 32 in deathmatch
      #pragma omp atomic 
      NUM_LOST++;
      omp_unset_lock(&array_lock);
      return;
   }
   redundant[num_redundant++] = newcomer;
   #pragma omp atomic
   NUM_ARRAY_INSERTS++;
   if (num_redundant > PEAK_REDUNDANT){
      PEAK_REDUNDANT = num_redundant;
   }
   omp_unset_lock(&array_lock);
}

// Scan the array. Returns 1 and writes the value if found 
// stop: if not NULL, the scan gives up as soon as *stop becomes nonzero.
// the table side sets it when it finds the player first.
int array_lookup(uint64_t session_id, uint32_t* value_out, const int* stop){
   omp_set_lock(&array_lock);
   for (int i = 0; i < num_redundant; i++){
      if (stop != NULL && *stop){
         omp_unset_lock(&array_lock);
         return 0;   // the table already answered
      }
      if (redundant[i].player.session_id == session_id){
         *value_out = redundant[i].value;
         omp_unset_lock(&array_lock);
         return 1;
      }
   }
   omp_unset_lock(&array_lock);
   return 0;
}

// Remove from the array: swap-and-pop, like player_leave does with connected.
int array_delete(uint64_t session_id, const int* stop){
   omp_set_lock(&array_lock);
   for (int i = 0; i < num_redundant; i++){
      if (stop != NULL && *stop){
         omp_unset_lock(&array_lock);
         return 0;
      }
      if (redundant[i].player.session_id == session_id){
         redundant[i] = redundant[--num_redundant];
         redundant[num_redundant] = EMPTY_SLOT;
         omp_unset_lock(&array_lock);
         return 1;
      }
   }
   omp_unset_lock(&array_lock);
   return 0;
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

   #pragma omp atomic
   NUM_INSERTED++;

   struct slot newcomer;
   newcomer.player = player;
   newcomer.value = value;
   newcomer.ev_count = 0;

   // Case 1: one of the two nests is empty. Found a home! 
   uint64_t nests[2] = { n0, n1 };
   // one at a time to avoid deadlocks in the same call
   for (int i = 0; i < 2; i++){
      // lock section of table where it resides
      lock_stripe_of(nests[i]);
      if (table[nests[i]].player.session_id == 0){
         table[nests[i]] = newcomer;
         unlock_stripe_of(nests[i]);
         return;
      }
      
      unlock_stripe_of(nests[i]);
   }

/* We lose a nice distribution quality for fewer barriers
   // Case 2: both nests are full. Evict the least evicted tenant
   uint64_t from = n0;
   if (table[n1].ev_count < table[n0].ev_count){
      from = n1;
   }
   ev_counts could change if inserts are done in parallel,
   instead lets just kick one of the two nested players
   say n0.
*/
   // Case 2: both nests are full. Evict n0
   uint64_t from = n0;

   lock_stripe_of(from); // lock the stripe we evict from
   struct slot ev_tenant = table[from]; // the tenant we kick out
   table[from] = newcomer;   // the newcomer takes its place
   unlock_stripe_of(from);
   ev_tenant.ev_count++;
   #pragma omp atomic
   NUM_EVICTIONS++;
   int displaced = 1;       // tenants this insert has pushed out so far

   // The evicted tenant tries its OTHER nest; repeat to limit or empty nest

   while (1){

      // Limit 1: this tenant has now been evicted too many times in its life.
      if (ev_tenant.ev_count > MAX_EVICTIONS){
         #pragma omp atomic
         NUM_ARRAY_VIA_LIFETIME++;
         array_insert(ev_tenant);   // instead of losing them
         return;
      }

      uint64_t a, b;
      get_nests(ev_tenant.player.session_id, table_size, &a, &b);
      uint64_t to = (from == a) ? b : a;   // the nest it was NOT in

      // lock the stripe of the nest ev was not originally in 
      lock_stripe_of(to);
      if (table[to].player.session_id == 0){
         table[to] = ev_tenant;                // found a home
         unlock_stripe_of(to);
         return;
      }

      // Limit 2: this insert already pushed out MAX_EVICTIONS tenants.
      if (displaced >= MAX_EVICTIONS){
         unlock_stripe_of(to);
         #pragma omp atomic 
         NUM_ARRAY_VIA_CHAIN++;
         array_insert(ev_tenant);   // instead of losing them
         return;
      }

      // Swap/recursion: evicted tenant moves in, the tenant there becomes the new carry over.
      struct slot next = table[to];
      table[to] = ev_tenant;
      // finished with stripe of last evicted tenant
      unlock_stripe_of(to);

      next.ev_count++;
      #pragma omp atomic
      NUM_EVICTIONS++;
      displaced++;

      // we dont need to lock here, since the loop restarts and we lock 
      // stripe of to

      ev_tenant = next;
      from  = to; // new carry over came from to...
   }
}


// Lookup: check both nests and array. Returns 1 if found in nest
// and write the value to value_out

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
   // not in either nest: scan the redundant array
   if (array_lookup(session_id, value_out, NULL)){ // returns 1 found : 0
      return 2;
   }
   return 0;
}


// Delete: check both nests and array, clear the slot it's in.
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
   // not in either nest: remove from the redundant array
   return array_delete(session_id, NULL);
}


/* -- Game logic -- */

#define TICK_RATE 64
#define START_PLAYERS 25
#define MAX_PLAYERS 32
#define LEAVE_CHANCE 0.002 // players leave and join infrequently
#define JOIN_CHANCE 0.01

// an input from the client

struct usercmd{
   uint64_t session_id;
   int move_x;
   int move_y;
   int buttons;
};

// information kept in the server about a player

struct player_state{
   uint64_t session_id;
   int x, y;   // coordinates
   int buttons;  // array of various inputs
   int inputs_processed;
};

// where the player state is actually stored
struct player_state states[MAX_PLAYERS];

int free_rows[MAX_PLAYERS]; // empty rows of states to use
int num_free = 0;

int connected[MAX_PLAYERS]; // rows of active player states
int num_connected = 0; // at start, nobody is connected

// timers

uint64_t DMATCH_INSERT = 0;
uint64_t DMATCH_LOOKUP = 0;
uint64_t DMATCH_DELETE = 0;
uint64_t DMATCH_GAME = 0;

uint64_t NUM_JOINS = 0;
uint64_t NUM_LEAVES = 0;
uint64_t NUM_LOOKUPS = 0;
uint64_t NUM_MISSED_INPUTS = 0; // inputs from a player the table dropped

double random_unit(void){ // to generate player movements 
   return (double)rand() / ((double)RAND_MAX + 1.0); // 0 <= x < 1
}

// insert player into server
void player_join(struct slot* table, uint64_t table_size){
   if (num_free == 0){ // no space in the lobby
      return;
   }

   // MAX_PLAYERS == 32 means first player to join gets free_rows[31]
   int row = free_rows[--num_free]; // decrement num_free and take spot

   // initialize a player with random coordinates
   // and no processed inputs
   // in the available row
   struct player_state* p = &states[row];
   p->session_id = generate_session_id();
   p->x = rand() % 1000; // give it some random coordinates
   p->y = rand() % 1000;
   p->buttons = 0;
   p->inputs_processed = 0;

   // now there is a place in the array for the player state
   // translate player session_id to the hash table player struct
   struct playerTag player;
   player.session_id = p->session_id;

   // then time the insertion to the table
   uint64_t start = ReadTSC();
   hash_insert(table, table_size, player, (uint32_t)row);
   DMATCH_INSERT += ReadTSC() - start;

   // player joins connected rows and increases num_connected
   connected[num_connected++] = row;
   NUM_JOINS++;
}


// player leaves the server
// opposite of player_join()
// uses delete instead of insert
void player_leave(struct slot* table, uint64_t table_size){
   // nobody to delete
   if (num_connected == 0) return;

   // command a random player to rage quit
   int k = rand() % num_connected;
   int row = connected[k];

   // time the random deletion
   // accessed here as a random member of connected
   // plugged into states (the player state array) to
   // produce the session_id(). 
   uint64_t start = ReadTSC();
   hash_delete(table, table_size, states[row].session_id);
   DMATCH_DELETE += ReadTSC() - start;

   // disconnect the leaving player by copying the last element of 
   // num_connected to connected[k] and decrementing num_connected
   // so the loop ignores values outside of bounds. 
   connected[k] = connected[--num_connected];
   // give its space back to the community
   free_rows[num_free++] = row;

   NUM_LEAVES++;
}

// we make an input for feeding our hash table given a session id
struct usercmd make_input(uint64_t session_id){
   struct usercmd cmd;
   cmd.session_id = session_id;
   // fancy trick to get -1, 0, or 1 
   cmd.move_x = rand() % 3 - 1;
   cmd.move_y = rand() % 3 - 1;
   cmd.buttons = rand() % 16;
   return cmd;
}


// game logic for an input; copy info from command to player state
// using hash_lookup in main()
void apply_input(int row, const struct usercmd* cmd){
   struct player_state* p = &states[row];
   p->x += cmd->move_x;
   p->y += cmd->move_y;
   p->buttons = cmd->buttons;
   p->inputs_processed++;
}


// AI generated** functions to average our lookup calculation
/* How long does one timer measurement (ReadTSC, ReadTSC, subtract)
   take by itself? Inserts and deletes are timed one call at a time,
   so each of their measurements includes this cost once. Lookups
   are timed per tick for a whole batch. Subtracting it makes the
   averages comparable.

   - Claude
*/

// basically run ReadTSC() a bunch and average the time it takes
// to get an estimate for what its adding to our times.
double measure_timer_overhead(void){
   int reps = 1000000;
   uint64_t total = 0;
   for (int i = 0; i < reps; i++){
      uint64_t start = ReadTSC();
      total += ReadTSC() - start;
   }
   return ElapsedTime(total) / reps;
}

/* Average seconds per operation, with the timer overhead taken out 

   - Claude
*/

double per_op(double total_time, uint64_t measurements, 
              double overhead, uint64_t count){
   if (count == 0){ return 0.0; }

   double t = (total_time - (double)measurements * overhead) / (double)count;
   if (t < 0.0) { t = 0.0; }

   return t;
}

int main(int argc, char* argv[]){

   if (argc > 4){
      printf("Usage: %s <table_size> <seconds> [seed]\n", argv[0]);
      return 1;
   }
   long seconds = 300;
   long table_size_in = 64;
   unsigned int seed = (unsigned int)time(NULL);

   if (argc > 1){
      table_size_in = atol(argv[1]);
   }
   if (argc > 2){
      seconds = atol(argv[2]);
   }
   if (argc > 3){
      seed = (unsigned int)atoi(argv[3]);
   } 
 

   if (seconds <= 0 || table_size_in < 2){
      printf("Error: table_size must be at least 2, seconds must be"
             "greater than zero\n");
      return 1;
   }

   uint64_t table_size = (uint64_t)table_size_in;
   
   long num_ticks = seconds * TICK_RATE;

   srand(seed);

   // the table, every slot set to empty
   struct slot* table = malloc((size_t)table_size * sizeof(struct slot));
   if (table == NULL){
      printf("allocation error while creating hash table\n");
      return 1;
   }
   for (uint64_t i = 0; i < table_size; i++){
      table[i] = EMPTY_SLOT;
   }

   // every row starts free so hand them out from the top
   for (int r = MAX_PLAYERS - 1; r >= 0; r--){
      free_rows[num_free++] = r;
   }

   struct usercmd inputs[MAX_PLAYERS];
   int rows[MAX_PLAYERS]; // a row for each input to belong to

   InitTSC();

   for (int i = 0; i < START_PLAYERS; i++){
      player_join(table, table_size);
   }

   uint64_t worst_tick = 0;

   int peak_players = num_connected;

   long missed = 0;
   long array_hits = 0;
   uint64_t tick_start = 0;
   uint64_t lookup_start = 0;

   #pragma omp parallel default(none) \
           shared(num_connected, missed, array_hits, tick_start, \
                  lookup_start, worst_tick, peak_players, num_ticks, \
                  table, table_size, inputs, rows, states, connected, \
                  DMATCH_LOOKUP, DMATCH_GAME, NUM_LOOKUPS, \
                  NUM_MISSED_INPUTS, NUM_ARRAY_HITS)
   {

      for (long tick = 0; tick < num_ticks; tick++){
         // make one input for every player connected serially
         #pragma omp single
         {
            for (int k = 0; k < num_connected; k++){
               inputs[k] = make_input(states[connected[k]].session_id);
            }
            missed = 0;
            array_hits = 0; // replace NUM_ARRAY_HITS
            tick_start = ReadTSC();
            lookup_start = ReadTSC();
         } // barrier: all players wait for inputs to be generated
      
         // lookup who sent the input
         // avoid race conditions
         // in this loop each thread gets its own missed and array_hits
         // static since loop iterations are roughly equivalent

         #pragma omp for schedule(static) reduction(+:missed, array_hits)
         for (int k = 0; k < num_connected; k++){
            uint32_t row;
            int found = hash_lookup(table, table_size, inputs[k].session_id, &row);
            if (found){
               rows[k] = (int)row; // the table says states[row] holds
                                // the inputs we are about to apply 
               if (found == 2) { array_hits++; } // answered by array
            } else {
               rows[k] = -1;       // the table says it lost the player
               missed++;
            }
         } // barrier: all lookups wait to finish
         // now apply all inputs serially
         #pragma omp single
         {
            uint64_t start;
            DMATCH_LOOKUP += ReadTSC() - lookup_start;
            NUM_LOOKUPS += (uint64_t)num_connected;
            NUM_MISSED_INPUTS += (uint64_t)missed;
            NUM_ARRAY_HITS += (uint64_t)array_hits;

            // apply every input 
            start = ReadTSC();
            for (int k = 0; k < num_connected; k++){
               if (rows[k] >= 0){
                  // send the inputs we made
                  apply_input(rows[k], &inputs[k]);
               }
            }
            DMATCH_GAME += ReadTSC() - start;

            // players leave according to LEAVE_CHANCE
            if (random_unit() < LEAVE_CHANCE){
               player_leave(table, table_size);
            }

            // players join according to JOIN_CHANCE
            if (num_connected < START_PLAYERS && random_unit() < JOIN_CHANCE){
               player_join(table, table_size);
            }
      
            // current cycle count minus the count at the start gives how many 
            // CPU cycles this work took

            uint64_t tick_cost = ReadTSC() - tick_start;
            if (tick_cost > worst_tick){
               worst_tick = tick_cost;
            }
            if (num_connected > peak_players){
               peak_players = num_connected;
            }
         } // barrier: the next tick starts
      }
   }

   // reporting 

   double budget = 1.0 / TICK_RATE;
   double insert_time = ElapsedTime(DMATCH_INSERT);
   double lookup_time = ElapsedTime(DMATCH_LOOKUP);
   double delete_time = ElapsedTime(DMATCH_DELETE);
   double game_time = ElapsedTime(DMATCH_GAME);
   double server_time = insert_time + lookup_time + delete_time + game_time;

   printf("deathmatch simulated for %ld seconds at %d Hz with %" PRIu64 " slots\n",  
           seconds, TICK_RATE, table_size);

   printf("players: %d at start, %" PRIu64 " joins in total, %" PRIu64 " leaves, "
          "%d at the end, peak %d\n\n",
          START_PLAYERS, NUM_JOINS, NUM_LEAVES, num_connected, peak_players);

   printf("Insert time: %f s  (%" PRIu64 " inserts)\n", insert_time, NUM_JOINS);
   printf("Lookup time: %f s  (%" PRIu64 " lookups)\n", lookup_time, NUM_LOOKUPS);
   printf("Delete time: %f s  (%" PRIu64 " deletes)\n", delete_time, NUM_LEAVES);
   printf("Game logic time (computing work on the player data):  %f s\n\n", game_time);

   double overhead = measure_timer_overhead();

   double insert_avg = per_op(insert_time, NUM_JOINS, overhead, NUM_JOINS);

   double lookup_avg = per_op(lookup_time, (uint64_t)num_ticks, overhead, NUM_LOOKUPS);
   
   double delete_avg = per_op(delete_time, NUM_LEAVES, overhead, NUM_LEAVES);

   printf("Averages with overhead of %.1f ns per measurement removed:\n", overhead * 1e9);
   printf("\tInsert: %8.1f ns\n", insert_avg * 1e9);
   printf("\tLookup: %8.1f ns\n", lookup_avg * 1e9);
   printf("\tDelete: %8.1f ns\n", delete_avg * 1e9);

   printf("average tick: %.3f us of a %.3f ms budget (%.4f%% used)\n",
          server_time / num_ticks * 1e6, budget * 1e3,
          100.0 * (server_time / num_ticks) / budget);
   printf("worst tick:   %.3f us\n", ElapsedTime(worst_tick) * 1e6);
   printf("\n");
   printf("table: evictions %" PRIu64 ", sent to the redundant array %" PRIu64
          " (via chain %" PRIu64 ", via lifetime %" PRIu64 "), lost %" PRIu64 " (array full)\n",
          NUM_EVICTIONS, NUM_ARRAY_INSERTS, NUM_ARRAY_VIA_CHAIN, NUM_ARRAY_VIA_LIFETIME, NUM_LOST);
   printf("redundant array: peak %d players, %d at the end, answered %" PRIu64
          " lookups (%.2f%%)\n",
          PEAK_REDUNDANT, num_redundant, NUM_ARRAY_HITS,
          100.0 * (double)NUM_ARRAY_HITS / (double)NUM_LOOKUPS);
   printf("inputs dropped because the table had lost the player: %" PRIu64 "\n",
          NUM_MISSED_INPUTS);
 

   free(table);

   return 0;

}
