/*

A cuckoo-style table with two nests per player (from PRIME and
SECOND_PRIME, see get_nests) plus a redundant array: a small linear
"stash" that catches players whose two nests are both full.

Game logic is the same.

Lookup and delete are each split into a TABLE part and an ARRAY part
(table_lookup / array_lookup, table_delete / array_delete). In this
serial version they run one after the other. 
array_lookup takes a "stop" flag which will help terminate the search 
when the table side has found the player (when this is parallelized).

serial
*/

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <inttypes.h>
#include <time.h>

#include "murmur3.h"   // MurmurHash3_x64_128
#include "common.h"

#define HASH_SEED     0x9737baacU   // fixed, so a key always hashes the same way


// The player only knows who it is. 8 bytes.
// session_id == 0 is reserved for empty.

struct playerTag{
   uint64_t session_id;
};

// One nest in the table: the player and the value (its row in states).
// ev_count is kept so the struct matches ruthless but this table never uses it.
struct slot{
   struct playerTag player;
   uint32_t value;
   uint8_t  ev_count;
};

// An empty slot, used to initialize the table and to clear a slot
static const struct slot EMPTY_SLOT = { {0}, 0, 0 };


// The redundant array. A player is in exactly one place: one of its
// two nests OR here. Connected players never exceed MAX_PLAYERS, so the
// array never needs more room than that.
#define ARRAY_CAP 32           // must be >= MAX_PLAYERS (set in the game section)

struct slot redundant[ARRAY_CAP];
int num_redundant = 0;


// Counters for the report
uint64_t NUM_TABLE_INSERTS = 0;   // landed in a nest
uint64_t NUM_ARRAY_INSERTS = 0;   // both nests full, went to the array
uint64_t NUM_LOST = 0;   // array is full not accepting newcomers 
uint64_t NUM_ARRAY_HITS = 0;   // lookups answered by the array
uint64_t NUM_SUCC_DELETIONS = 0;
int PEAK_REDUNDANT     = 0;   // most players in the array at once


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


/* ---- the redundant array ---- */

// Append to the end of the array.
void array_insert(struct slot newcomer){
   if (num_redundant == ARRAY_CAP){ // 32 in deathmatch
      NUM_LOST++;
      return;
   }
   redundant[num_redundant++] = newcomer;
   NUM_ARRAY_INSERTS++;
   if (num_redundant > PEAK_REDUNDANT){
      PEAK_REDUNDANT = num_redundant;
   }
}

// Scan the array. Returns 1 and writes the value if found.
// stop: if not NULL, the scan gives up as soon as *stop becomes nonzero.
// In this serial version it is always NULL. In the parallel version the
// table side sets it when it finds the player first.
int array_lookup(uint64_t session_id, uint32_t* value_out, const int* stop){
   for (int i = 0; i < num_redundant; i++){
      if (stop != NULL && *stop){
         return 0;   // the table already answered
      }
      if (redundant[i].player.session_id == session_id){
         *value_out = redundant[i].value;
         return 1;
      }
   }
   return 0;
}

// Remove from the array: swap-and-pop, like player_leave does with connected.
int array_delete(uint64_t session_id, const int* stop){
   for (int i = 0; i < num_redundant; i++){
      if (stop != NULL && *stop){
         return 0;
      }
      if (redundant[i].player.session_id == session_id){
         redundant[i] = redundant[--num_redundant];
         redundant[num_redundant] = EMPTY_SLOT;
         return 1;
      }
   }
   return 0;
}


/* ---------------- the hash table ---------------- */

int table_lookup(struct slot* table, uint64_t table_size,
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

int table_delete(struct slot* table, uint64_t table_size, uint64_t session_id){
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


/* ---------------- what the game calls ---------------- */

void hash_insert(struct slot* table, uint64_t table_size,
                 struct playerTag player, uint32_t value){
   uint64_t n0, n1;
   get_nests(player.session_id, table_size, &n0, &n1);

   struct slot newcomer;
   newcomer.player = player;
   newcomer.value = value;
   newcomer.ev_count = 0;

   // if slot is empty
   if (table[n0].player.session_id == 0){
      table[n0] = newcomer;
      NUM_TABLE_INSERTS++;
      return;
   }
   if (table[n1].player.session_id == 0){
      table[n1] = newcomer;
      NUM_TABLE_INSERTS++;
      return;
   }

   // both nests are full
   // insert to linear redundant array
   array_insert(newcomer);
}

// Serial: table first, then the array only if the table missed.
int hash_lookup(struct slot* table, uint64_t table_size,
                uint64_t session_id, uint32_t* value_out){
   if (table_lookup(table, table_size, session_id, value_out)){
      return 1;
   }
   if (array_lookup(session_id, value_out, NULL)){
      NUM_ARRAY_HITS++;
      return 1;
   }
   return 0;
}

int hash_delete(struct slot* table, uint64_t table_size, uint64_t session_id){
   if (table_delete(table, table_size, session_id)){
      NUM_SUCC_DELETIONS++;
      return 1;
   }
   if (array_delete(session_id, NULL)){
      NUM_SUCC_DELETIONS++;
      return 1;
   }
   return 0;
}


/* -- Game logic -- */

#define TICK_RATE 64
#define START_PLAYERS 25
#define MAX_PLAYERS 32
#if ARRAY_CAP < MAX_PLAYERS
#error "ARRAY_CAP must be at least MAX_PLAYERS"
#endif
#define LEAVE_CHANCE 0.002 // players leave and join infrequently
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
      results to player states array index for that user. 0. Do it each tick! */

   for (long tick = 0; tick < num_ticks; tick++){ // 0

      // make one input for every player connected (not timed) // 1
      for (int k = 0; k < num_connected; k++){
         inputs[k] = make_input(states[connected[k]].session_id);
      }

      uint64_t tick_start = ReadTSC();

      // lookup who sent the input // 2
      uint64_t start = ReadTSC();
      for (int k = 0; k < num_connected; k++){
         uint32_t row;
         if (hash_lookup(table, table_size, inputs[k].session_id, &row)){
            rows[k] = (int)row;   // the table says states[row] holds this player
         } else {
            rows[k] = -1;         // the table lost the player
            NUM_MISSED_INPUTS++;
         }
      }
      DMATCH_LOOKUP += ReadTSC() - start;
      NUM_LOOKUPS += (uint64_t)num_connected;

      // apply every input // 3
      start = ReadTSC();
      for (int k = 0; k < num_connected; k++){
         if (rows[k] >= 0){
            apply_input(rows[k], &inputs[k]);
         }
      }
      DMATCH_GAME += ReadTSC() - start;

      // players leave according to LEAVE_CHANCE
      if (random_unit() < LEAVE_CHANCE){
         player_leave(table, table_size);
      }

      // players join according to JOIN_CHANCE, only to refill the lobby
      if (num_connected < START_PLAYERS && random_unit() < JOIN_CHANCE){
         player_join(table, table_size);
      }

      uint64_t tick_cost = ReadTSC() - tick_start;
      if (tick_cost > worst_tick){
         worst_tick = tick_cost;
      }
      if (num_connected > peak_players){
         peak_players = num_connected;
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
   printf("table: %" PRIu64 " inserts into nests, %" PRIu64 " into the redundant array"
          " (array full: %" PRIu64 ")\n",
          NUM_TABLE_INSERTS, NUM_ARRAY_INSERTS, NUM_LOST);
   printf("redundant array: peak %d players, %d at the end, answered %" PRIu64
          " lookups (%.2f%%)\n",
          PEAK_REDUNDANT, num_redundant, NUM_ARRAY_HITS,
          100.0 * (double)NUM_ARRAY_HITS / (double)NUM_LOOKUPS);
   printf("successful deletions %" PRIu64 " of %" PRIu64 ".\n",
          NUM_SUCC_DELETIONS, NUM_LEAVES);
   printf("inputs dropped because the table had lost the player: %" PRIu64 "\n",
          NUM_MISSED_INPUTS);
 

   free(table);

   return 0;

}
