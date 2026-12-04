/*

A cuckoo hash table that uses MurmurHash3 to pick two possible nests
for every player, with a hard eviction limit of MAX_EVICTIONS 

Runs a game session. Reports the average time of each:

   1. insert  every generated player including START_PLAYERS
   2. lookup  every connected player 32 times each second
   3. delete  a random player every (few) second(s) 

The game session is a simulated 10 minutes (600 seconds) or 19200 ticks at 32 ticks a second.
Actually faster because the server doesn't sleep after each tick, it updates back to back.

Run:
   ./ruthless_cuckoo_murmur <table_size> <seconds> [seed]

Parallel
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

// One nest in the table tracks the player, a value or payload or index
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


/* -- Game Logic -- */



#define TICK_RATE 32 
#define START_PLAYERS 750 
#define MAX_PLAYERS 1000 
#define LEAVE_CHANCE 0.02 // players leave and join frequently
#define JOIN_CHANCE 0.01

// an input from the client

struct usercmd{
   uint64_t session_id;
   int move_x;
   int move_y;
   int buttons;
};

// information kept in the server about a player.
// the value stored in the slot corresponding to 
// a player's session_id points to a player_state
// with the same session_id in a smaller state array

struct player_state{
   uint64_t session_id;
   int x, y;   // coordinates
   int buttons;  // array of various inputs
   int inputs_processed;
};

// where the player state is actually stored

struct player_state states[MAX_PLAYERS];

// and useful information about that array of states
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

   // initialize a random player
   // in the available row
   struct player_state* p = &states[row];
   p->session_id = generate_session_id();
   p->x = rand() % 1000; // give it some random coordinates
   p->y = rand() % 1000;
   p->buttons = 0;
   p->inputs_processed = 0;

   // now there is a place in the array for the player state
   // translate player session_id to the hash table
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


/* ---  End Game Logic  --- */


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
   long seconds = 600;
   long table_size_in = 2048;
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

   // every row starts free so count them out from the top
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

   /* 1. generating inputs, 2. matching them to a user, 3. applying
      results to player states array index for that user. 0. Do it each tick!

      Shared data between threads declared outside of loop
   */

   long missed = 0;
   uint64_t tick_start = 0;
   uint64_t lookup_start = 0;

   #pragma omp parallel default(none) \
           shared(num_connected, missed, tick_start, lookup_start, worst_tick, \
                  peak_players, num_ticks, table, table_size, inputs, rows, \
                  states, connected, DMATCH_LOOKUP, DMATCH_GAME, NUM_LOOKUPS, \
                  NUM_MISSED_INPUTS)
   {
      for (long tick = 0; tick < num_ticks; tick++){ // 0
         // make one input for every player connected
         #pragma omp single
         {
            for (int k = 0; k < num_connected; k++){ // 1
               inputs[k] = make_input(states[connected[k]].session_id);
            }
            missed = 0;
            tick_start = ReadTSC();
            lookup_start = ReadTSC();
         } // barrier: all players wait for inputs to be generated
      
         // lookup who sent the input // 2 
         #pragma omp for schedule(static) reduction(+:missed)
         for (int k = 0; k < num_connected; k++){
            uint32_t row;
            if (hash_lookup(table, table_size, inputs[k].session_id, &row)){
               rows[k] = (int)row; // the table says states[row] holds
                                   // the inputs we are about to apply 
            } else {
               rows[k] = -1;       // the table says it lost the player
               missed ++;
            }
         } // barrier: all lookups are done
         #pragma omp single
         {
            uint64_t start;
            DMATCH_LOOKUP += ReadTSC() - lookup_start;
            NUM_LOOKUPS += (uint64_t)num_connected;
            NUM_MISSED_INPUTS += (uint64_t)missed;

            // apply every input // 3 
            start = ReadTSC();
            for (int k = 0; k < num_connected; k++){
               if (rows[k] >= 0){
                  // send the inputs we made
                  apply_input(rows[k], &inputs[k]);
               }
            }
      
            DMATCH_GAME += ReadTSC() - start;

            // players leave according to LEAVE_CHANCE
            // remember this is run every tick
            if (random_unit() < LEAVE_CHANCE){
               player_leave(table, table_size);
            }

            // players join according to JOIN_CHANCE
            // runs every tick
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

   printf("match simulated for %ld seconds at %d Hz with %" PRIu64 " slots\n",  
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
   printf("table: evictions %" PRIu64 ", lost %" PRIu64 " (via chain %" PRIu64
          ", via lifetime %" PRIu64 ")\n",
          NUM_EVICTIONS, NUM_LOST_VIA_CHAIN + NUM_LOST_VIA_LIFETIME,
          NUM_LOST_VIA_CHAIN, NUM_LOST_VIA_LIFETIME);
   printf("inputs dropped because the table had lost the player: %" PRIu64 "\n",
          NUM_MISSED_INPUTS);
 

   free(table);

   return 0;

}
