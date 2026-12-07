/*

A massive MMO server simulation (sizes set when compiling) on a hybrid cuckoo hash table.

Hash table: two nests per player from the two halves of MurmurHash3. A
newcomer always gets a nest; when both nests are full it evicts a tenant, which
moves to its other nest, and so on, up to MAX_EVICTIONS (2). A tenant who
would go past either limit is kept in a small redundant array instead.

The program is organized into four structs:

   struct hash_table  : the slots, the redundant array, the stripe locks,
                        and the table's counters
   struct lobby       : the players in the match: their states, the free
                        rows, and the rows of connected players
   struct tick_work   : one tick's list of operations (deletes, inserts,
                        lookups), built at the start of the tick
   struct match_stats : timers and counters for the report

Each tick:
   1. one thread builds the tick's operation list (plan_tick)
   2. all threads run the deletes, inserts and lookups together (omp for)
   3. one thread adds up the totals and applies the inputs (finish_tick)

   more joins and leaves per tick:
   gcc ... -DLEAVE_CHANCE=0.5 -DJOIN_CHANCE=0.9 ...

*/

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <inttypes.h>
#include <time.h>
#include <omp.h>

#include "murmur3.h"   // MurmurHash3_x64_128
#include "common.h"


/* ================================================================
   Settings
   ================================================================ */

/* ---- the hash table (struct hash_table) ---- */

#define HASH_SEED 0x9737baacU       // MurmurHash3 seed. Fixed, so a session id
                                    // always gets the same two nests.

#define MAX_EVICTIONS 2             // An insert may push out at most this many
                                    // tenants, and a tenant may be evicted at
                                    // most this many times in its life. Past
                                    // either limit, the tenant goes to the
                                    // redundant array.

#ifndef ARRAY_CAP
#define ARRAY_CAP     MAX_PLAYERS   // Slots in the redundant array. At least
#endif                              // MAX_PLAYERS, so it can hold every
                                    // connected player if it had to.

/* ---- stripe locks (inside struct hash_table) ---- */

#define SLOTS_PER_STRIPE 4          // Slots guarded by one lock.
                                    // Slot i belongs to stripe
                                    // (i / SLOTS_PER_STRIPE) % NUM_STRIPES.

#ifndef NUM_STRIPES
#define NUM_STRIPES      250        // Number of stripe locks. Set it to
#endif                              // table_size / 4 for one lock per stripe.

/* ---- the match (struct lobby, struct tick_work) ---- */

/* Sizes can be set when compiling, i.e.
   gcc ... -DSTART_PLAYERS=100000 -DMAX_PLAYERS=133334 -DNUM_STRIPES=50000 ...
   then run with table_size 200000
*/

#define TICK_RATE     32            // Server ticks per second.
#ifndef START_PLAYERS
#define START_PLAYERS 750           // Players at the start. Joins only happen
#endif                              // while the lobby is below this.
#ifndef MAX_PLAYERS
#define MAX_PLAYERS   (START_PLAYERS * 4 / 3) // Rows in the lobby's states array:
#endif                              // the most players that can ever be connected.

/* ---- churn: how often players come and go ----
   Both can be set when compiling, i.e. -DLEAVE_CHANCE=0.5 -DJOIN_CHANCE=0.9
*/

#ifndef LEAVE_CHANCE
#define LEAVE_CHANCE  0.02          // Chance per tick that one player leaves.
#endif
#ifndef JOIN_CHANCE
#define JOIN_CHANCE   0.01          // Chance per tick that one player joins
                                    // (only while below START_PLAYERS).
#endif
#ifndef CHURN_TRIES
#define CHURN_TRIES   1             // How many times per tick each chance is
#endif                              // rolled. With 100000 players, one leave
                                    // per tick is nothing; CHURN_TRIES=100 and
                                    // LEAVE_CHANCE=0.5 gives about 50.

/* ---- command-line defaults ---- */

#define DEFAULT_TABLE_SIZE 1000      // slots, if no table_size is given
#define DEFAULT_SECONDS    60       // simulated seconds, if none are given

/* ---- timing ---- */

#define TIMER_REPS 1000000          // empty timer measurements averaged to
                                    // estimate the timer's own cost

/* ---- checks on the settings ---- */

#if ARRAY_CAP < MAX_PLAYERS
#error "ARRAY_CAP must be at least MAX_PLAYERS"
#endif


/* ================================================================
   The hash table
   ================================================================ */


// The player only knows who it is. session_id == 0 means empty.
struct playerTag{
   uint64_t session_id;
};

// One nest: the player, its row in the lobby's states array, and how many
// times the current tenant has been evicted.
struct slot{
   struct playerTag player;
   uint32_t value;
   uint8_t  ev_count;
};

static const struct slot EMPTY_SLOT = { {0}, 0, 0 };

// Each lock gets a whole cache line to itself: padded out to CACHE_LINE bytes
// and aligned to start on a line boundary, so no two locks share a line.
#define CACHE_LINE 64

struct padded_lock{
   omp_lock_t lock;
   char pad[CACHE_LINE - sizeof(omp_lock_t)];
} __attribute__((aligned(CACHE_LINE)));

struct hash_table{
   struct slot* slots;
   uint64_t size;

   struct padded_lock stripes[NUM_STRIPES]; // one lock per stripe of slots

   struct slot redundant[ARRAY_CAP];     // players whose nests were full
   int num_redundant;
   struct padded_lock array_lock;        // guards redundant[] and num_redundant

   // the table's own counters 
   // written by many threads so updated atomically)

   uint64_t inserted;
   uint64_t evictions;
   uint64_t to_array_via_chain;
   uint64_t to_array_via_lifetime;
   uint64_t lost;                        // array full
   int peak_redundant;
};


int table_init(struct hash_table* t, uint64_t size){
   t->slots = malloc((size_t)size * sizeof(struct slot));
   if (t->slots == NULL){
      return -1;
   }
   t->size = size;
   for (uint64_t i = 0; i < size; i++){
      t->slots[i] = EMPTY_SLOT;
   }
   for (int i = 0; i < NUM_STRIPES; i++){
      omp_init_lock(&t->stripes[i].lock);
   }
   omp_init_lock(&t->array_lock.lock);
   t->num_redundant = 0;
   t->inserted = 0;
   t->evictions = 0;
   t->to_array_via_chain = 0;
   t->to_array_via_lifetime = 0;
   t->lost = 0;
   t->peak_redundant = 0;
   return 0;
}

void table_free(struct hash_table* t){
   for (int i = 0; i < NUM_STRIPES; i++){
      omp_destroy_lock(&t->stripes[i].lock);
   }
   omp_destroy_lock(&t->array_lock.lock);
   free(t->slots);
}


// The two nests of a key, from the two halves of MurmurHash3.
void get_nests(const struct hash_table* t, uint64_t session_id,
               uint64_t* nest0, uint64_t* nest1){
   uint64_t hashes[2];
   MurmurHash3_x64_128(&session_id, (int)sizeof(session_id), HASH_SEED, hashes);
   *nest0 = hashes[0] % t->size;
   *nest1 = hashes[1] % t->size;
   if (*nest1 == *nest0){
      *nest1 = (*nest0 + 1) % t->size;   // cuckoo needs two different nests
   }
}

int stripe_of(uint64_t slot_index){
   return (int)((slot_index / SLOTS_PER_STRIPE) % NUM_STRIPES);
}

void lock_slot(struct hash_table* t, uint64_t slot_index){
   omp_set_lock(&t->stripes[stripe_of(slot_index)].lock);
}

void unlock_slot(struct hash_table* t, uint64_t slot_index){
   omp_unset_lock(&t->stripes[stripe_of(slot_index)].lock);
}

/* Before, I was locking one line after the other in a for loop
   This allowed for the non-locked player to change during operations

   Now, both locks are active during the operation, and released afterwards
*/

void lock_two(struct hash_table* t, uint64_t a, uint64_t b){
   int sa = stripe_of(a);
   int sb = stripe_of(b);
   // the lower stripe is locked first to avoid deadlocking
   if (sa > sb){
      uint64_t tmp = sa;
      sa = sb;
      sb = tmp; 
   }
   omp_set_lock(&t->stripes[sa].lock);
   if (sb != sa){ // sb == sa = done
      omp_set_lock(&t->stripes[sb].lock);
   }
}

void unlock_two(struct hash_table* t, uint64_t a, uint64_t b ){
   int sa = stripe_of(a);
   int sb = stripe_of(b);
   omp_unset_lock(&t->stripes[sa].lock);
   if (sb != sa){
      omp_unset_lock(&t->stripes[sb].lock);
   }
}
/* ---- the redundant array (one lock for the whole array) ---- */

void array_insert(struct hash_table* t, struct slot s){
   omp_set_lock(&t->array_lock.lock);
   if (t->num_redundant == ARRAY_CAP){
      t->lost++;
   } else {
      t->redundant[t->num_redundant++] = s;
      if (t->num_redundant > t->peak_redundant){
         t->peak_redundant = t->num_redundant;
      }
   }
   omp_unset_lock(&t->array_lock.lock);
}

int array_lookup(struct hash_table* t, uint64_t session_id, uint32_t* value_out){
   int found = 0;
   omp_set_lock(&t->array_lock.lock);
   for (int i = 0; i < t->num_redundant; i++){
      if (t->redundant[i].player.session_id == session_id){
         *value_out = t->redundant[i].value;
         found = 1;
         break;
      }
   }
   omp_unset_lock(&t->array_lock.lock);
   return found;
}

int array_delete(struct hash_table* t, uint64_t session_id){
   int found = 0;
   omp_set_lock(&t->array_lock.lock);
   for (int i = 0; i < t->num_redundant; i++){
      if (t->redundant[i].player.session_id == session_id){
         t->redundant[i] = t->redundant[--t->num_redundant];   // swap-and-pop
         t->redundant[t->num_redundant] = EMPTY_SLOT;
         found = 1;
         break;
      }
   }
   omp_unset_lock(&t->array_lock.lock);
   return found;
}


/* ---- insert, lookup, delete: one stripe locked at a time ---- */

void hash_insert(struct hash_table* t, struct playerTag player, uint32_t value){
   uint64_t n0, n1;
   get_nests(t, player.session_id, &n0, &n1);

   struct slot newcomer;
   newcomer.player = player;
   newcomer.value = value;
   newcomer.ev_count = 0;

   #pragma omp atomic
   t->inserted++;

   lock_two(t, n0, n1);

   // Case 1: one of the two nests is empty. Found a home!
   if (t->slots[n0].player.session_id == 0){
      t->slots[n0] = newcomer;
      unlock_two(t, n0, n1);
      return;
   }
   if (t->slots[n1].player.session_id == 0){
      t->slots[n1] = newcomer;
      unlock_two(t, n0, n1);
      return;
   }

   // Case 2: both nests full. The newcomer takes nest 0; its tenant is carried.
   uint64_t from = n0;
   struct slot ev_tenant = t->slots[from];
   t->slots[from] = newcomer;
   unlock_two(t, n0, n1);

   if (ev_tenant.player.session_id == 0){
      return;   // while we did that work another thread emptied the nest 
                // nobody to carry the eviction chain on...
   }

   ev_tenant.ev_count++;
   #pragma omp atomic
   t->evictions++;
   int displaced = 1;

   // The evicted tenant tries its OTHER nest; repeat to a limit or an empty nest.
   while (1){
      // Limit 1: evicted too many times in its life
      if (ev_tenant.ev_count > MAX_EVICTIONS){
         #pragma omp atomic
         t->to_array_via_lifetime++;
         array_insert(t, ev_tenant);
         return;
      }

      uint64_t a, b;
      get_nests(t, ev_tenant.player.session_id, &a, &b);
      uint64_t to = (from == a) ? b : a;

      lock_slot(t, to);
      if (t->slots[to].player.session_id == 0){
         t->slots[to] = ev_tenant;      // found a home
         unlock_slot(t, to);
         return;
      }

      // Limit 2: this insert already pushed out MAX_EVICTIONS tenants
      if (displaced >= MAX_EVICTIONS){
         unlock_slot(t, to);
         #pragma omp atomic
         t->to_array_via_chain++;
         array_insert(t, ev_tenant);
         return;
      }

      struct slot next = t->slots[to];  // swap: carry moves in, tenant moves out
      t->slots[to] = ev_tenant;
      unlock_slot(t, to);

      next.ev_count++;
      #pragma omp atomic
      t->evictions++;
      displaced++;
      ev_tenant = next;
      from = to;
   }
}

// Returns 1 if found in a nest, 2 if found in the redundant array, 0 if not.
int hash_lookup(struct hash_table* t, uint64_t session_id, uint32_t* value_out){
   uint64_t n0, n1;
   get_nests(t, session_id, &n0, &n1);

   if (t->slots[n0].player.session_id == session_id){
      *value_out = t->slots[n0].value;
      return 1;
   }
   if (t->slots[n1].player.session_id == session_id){
      *value_out = t->slots[n1].value;
      return 1;
   }
   if (array_lookup(t, session_id, value_out)){
      return 2;
   }
   return 0;
}

// Returns 1 if the player was found and removed.
int hash_delete(struct hash_table* t, uint64_t session_id){
   uint64_t n0, n1;
   get_nests(t, session_id, &n0, &n1);

   lock_two(t, n0, n1);
   int found = 0;

   if (t->slots[n0].player.session_id == session_id){
      t->slots[n0] = EMPTY_SLOT;
      found = 1;
   }
   else if (t->slots[n1].player.session_id == session_id){
      t->slots[n1] = EMPTY_SLOT;
      found = 1;
   }
   unlock_two(t, n1, n0);

   if (found){ return 1; }

   return array_delete(t, session_id);
}


/* ================================================================
   The game
   ================================================================ */


struct usercmd{              // an input from a client
   uint64_t session_id;
   int move_x, move_y;
   int buttons;
};

struct player_state{         // what the server keeps about a player
   uint64_t session_id;
   int x, y;
   int buttons;
   int inputs_processed;
};

// Who is in the match. Only ever changed by one thread (inside single).
struct lobby{
   struct player_state states[MAX_PLAYERS];
   int free_rows[MAX_PLAYERS];   // rows of states nobody uses
   int num_free;
   int connected[MAX_PLAYERS];   // rows of players in the match
   int num_connected;
};

// This tick's operations. Built by one thread, run by all threads.
// Operation numbers 0..n_ops-1: first the deletes, then the inserts,
// then the lookups.
struct tick_work{
   int leave_rows[MAX_PLAYERS];     // deletes
   int join_rows[MAX_PLAYERS];      // inserts
   struct usercmd inputs[MAX_PLAYERS];
   int input_rows[MAX_PLAYERS];     // which row sent inputs[k]
   int leaving[MAX_PLAYERS];        // 1 if that row leaves this tick
   int rows[MAX_PLAYERS];           // row found for inputs[k], -1 if none
   int n_leave, n_join, n_in, n_ops; // how many leaves joins, players and operations 
};

// Timers (TSC ticks) and counters for the report.
struct match_stats{
   uint64_t insert_t, lookup_t, delete_t;
   uint64_t inserts, lookups, deletes;
   uint64_t array_hits;       // lookups answered by the redundant array
   uint64_t leaver_misses;    // missed a player leaving that same tick
   uint64_t in_transit;       // missed a player who was NOT leaving
   uint64_t wrong_rows;       // found a row whose session id doesn't match
   uint64_t tick_t;           // all server work, summed over ticks
   uint64_t worst_tick;
};


double random_unit(void){
   return (double)rand() / ((double)RAND_MAX + 1.0);   // 0 <= x < 1
}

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

void lobby_init(struct lobby* l){
   l->num_free = 0;
   l->num_connected = 0;
   for (int r = MAX_PLAYERS - 1; r >= 0; r--){
      l->free_rows[l->num_free++] = r;
   }
}

// Take a free row and set up a new player in it. Returns the row, or -1 if full.
int new_player_row(struct lobby* l){
   if (l->num_free == 0){
      return -1;
   }
   int row = l->free_rows[--l->num_free];
   struct player_state* p = &l->states[row];
   p->session_id = generate_session_id();
   p->x = rand() % 1000;
   p->y = rand() % 1000;
   p->buttons = 0;
   p->inputs_processed = 0;
   return row;
}

// Pick a random connected player and take them out of the lobby.
// Returns their row, or -1 if nobody is connected.
int pick_leaver(struct lobby* l){
   if (l->num_connected == 0){
      return -1;
   }
   int k = rand() % l->num_connected;
   int row = l->connected[k];
   l->connected[k] = l->connected[--l->num_connected];
   return row;
}

struct usercmd make_input(uint64_t session_id){
   struct usercmd cmd;
   cmd.session_id = session_id;
   cmd.move_x = rand() % 3 - 1;
   cmd.move_y = rand() % 3 - 1;
   cmd.buttons = rand() % 16;
   return cmd;
}

void apply_input(struct lobby* l, int row, const struct usercmd* cmd){
   struct player_state* p = &l->states[row];
   p->x += cmd->move_x;
   p->y += cmd->move_y;
   p->buttons = cmd->buttons;
   p->inputs_processed++;
}


// plan out this tick's list of operations.
void plan_tick(struct tick_work* w, struct lobby* l){
   w->n_in = l->num_connected;
   for (int k = 0; k < w->n_in; k++){
      w->input_rows[k] = l->connected[k];
      w->inputs[k] = make_input(l->states[l->connected[k]].session_id);
   }

   w->n_leave = 0;
   for (int c = 0; c < CHURN_TRIES; c++){
      if (random_unit() < LEAVE_CHANCE){
         int row = pick_leaver(l);
         if (row >= 0){
            w->leaving[row] = 1;
            w->leave_rows[w->n_leave++] = row;
         }
      }
   }

   w->n_join = 0;
   for (int c = 0; c < CHURN_TRIES; c++){
      if (l->num_connected < START_PLAYERS && random_unit() < JOIN_CHANCE){
         int row = new_player_row(l);
         if (row >= 0){
            w->join_rows[w->n_join++] = row;
         }
      }
   }

   w->n_ops = w->n_leave + w->n_join + w->n_in;   // writes first, then lookups
}

// Apply the inputs for each connected player and finish this tick's lobby changes.
void finish_tick(struct tick_work* w, struct lobby* l){
   for (int k = 0; k < w->n_in; k++){
      if (w->rows[k] >= 0){
         apply_input(l, w->rows[k], &w->inputs[k]);
      }
   }
   // only now can leavers' rows be reused and joiners be looked up
   for (int i = 0; i < w->n_leave; i++){
      w->leaving[w->leave_rows[i]] = 0;
      l->free_rows[l->num_free++] = w->leave_rows[i];
   }
   for (int i = 0; i < w->n_join; i++){
      l->connected[l->num_connected++] = w->join_rows[i];
   }
}

/* Claude gave me this idea for measuring per operation timings for lookups in the serial
   and phased versions of this code. Now that lookups are run in the parallel region, each
   gets its own timer and the overhead is less relevant. To keep the program comparable 
   with earlier versions we will keep subtracting the overhead.
*/
// How long does one timer measurement (ReadTSC, ReadTSC, subtract) take
// by itself? Each insert, delete and lookup is timed once, so each
// includes this cost once; subtracting it gives the operation's own time.
double measure_timer_overhead(void){
   int reps = TIMER_REPS;
   uint64_t total = 0;
   for (int i = 0; i < reps; i++){
      uint64_t start = ReadTSC();
      total += ReadTSC() - start;
   }
   return ElapsedTime(total) / reps;
}

// Average seconds per operation, timer overhead removed.
double per_op(uint64_t total_t, uint64_t count, double overhead){
   if (count == 0){
      return 0.0;
   }
   double t = ElapsedTime(total_t) / (double)count - overhead;
   return (t < 0.0) ? 0.0 : t;
}


/* ================================================================
   main
   ================================================================ */

int main(int argc, char* argv[]){

   if (argc > 4){
      printf("Usage: %s [table_size] [seconds] [seed]\n", argv[0]);
      return 1;
   }
   long seconds = DEFAULT_SECONDS;
   long table_size_in = DEFAULT_TABLE_SIZE;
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
      printf("Error: table_size must be at least 2, seconds must be greater than zero\n");
      return 1;
   }
   long num_ticks = seconds * TICK_RATE;
   srand(seed);

   // static: these structs are big, and static also zeroes them
   static struct hash_table table;
   static struct lobby lobby;
   static struct tick_work work;
   static struct match_stats stats;

   if (table_init(&table, (uint64_t)table_size_in) != 0){
      printf("allocation error while creating hash table\n");
      return 1;
   }
   lobby_init(&lobby);
   InitTSC();

   // the starting players (serial)
   for (int i = 0; i < START_PLAYERS; i++){
      int row = new_player_row(&lobby);
      struct playerTag player = { lobby.states[row].session_id };
      uint64_t start = ReadTSC();
      hash_insert(&table, player, (uint32_t)row);
      stats.insert_t += ReadTSC() - start;
      stats.inserts++;
      lobby.connected[lobby.num_connected++] = row;
   }

   // per-tick totals
   uint64_t lookup_t = 0, insert_t = 0, delete_t = 0;
   uint64_t array_hits = 0, leaver_misses = 0, in_transit = 0, wrong_rows = 0;
   uint64_t tick_start = 0;

   #pragma omp parallel
   {
      for (long tick = 0; tick < num_ticks; tick++){

         // 1. plan the tick
         #pragma omp single
         {
            plan_tick(&work, &lobby);
            lookup_t = insert_t = delete_t = 0;
            array_hits = leaver_misses = in_transit = wrong_rows = 0;
            tick_start = ReadTSC();
         } // barrier

         // 2. all threads delete, insert and lookups at the same time
         #pragma omp for schedule(static) \
                 reduction(+:lookup_t, insert_t, delete_t, \
                             array_hits, leaver_misses, in_transit, wrong_rows)
         for (int op = 0; op < work.n_ops; op++){
            uint64_t start = ReadTSC();

            if (op < work.n_leave){    // delete
               int row = work.leave_rows[op];
               hash_delete(&table, lobby.states[row].session_id);
               delete_t += ReadTSC() - start;

            } else if (op < work.n_leave + work.n_join){   // insert
               int row = work.join_rows[op - work.n_leave];
               struct playerTag player = { lobby.states[row].session_id };
               hash_insert(&table, player, (uint32_t)row);
               insert_t += ReadTSC() - start;

            } else {  // lookup
               int k = op - work.n_leave - work.n_join;
               uint32_t row;
               int found = hash_lookup(&table, work.inputs[k].session_id, &row);
               lookup_t += ReadTSC() - start;

               if (found){
                  work.rows[k] = (int)row;
                  if (found == 2){
                     array_hits++;
                  }
                  // does that row really belong to this session id?
                  if (row >= MAX_PLAYERS ||
                      lobby.states[row].session_id != work.inputs[k].session_id){
                     wrong_rows++;
                     work.rows[k] = -1;   // don't move the wrong player
                  }
               } else {
                  work.rows[k] = -1;
                  if (work.leaving[work.input_rows[k]]){
                     leaver_misses++;
                  } else {
                     in_transit++;
                  }
               }
            }
         } // barrier

         // 3. one thread: add up, apply inputs, finish lobby changes
         #pragma omp single
         {
            stats.lookup_t += lookup_t;
            stats.insert_t += insert_t;
            stats.delete_t += delete_t;
            stats.lookups += (uint64_t)work.n_in;
            stats.inserts += (uint64_t)work.n_join;
            stats.deletes += (uint64_t)work.n_leave;
            stats.array_hits += array_hits;
            stats.leaver_misses += leaver_misses;
            stats.in_transit += in_transit;
            stats.wrong_rows += wrong_rows;

            finish_tick(&work, &lobby);

            uint64_t cost = ReadTSC() - tick_start;
            stats.tick_t += cost;
            if (cost > stats.worst_tick){
               stats.worst_tick = cost;
            }
         } // barrier: next tick
      }
   }

   /* ---- report ---- */
   double overhead = measure_timer_overhead();
   double tick_avg = ElapsedTime(stats.tick_t) / num_ticks;

   printf("massive mmo (%d players): %d threads, %" PRIu64 " slots, %ld s at %d Hz, seed %u\n",
          START_PLAYERS, omp_get_max_threads(), table.size, seconds, TICK_RATE, seed);
   printf("operations: %" PRIu64 " inserts, %" PRIu64 " lookups, %" PRIu64 " deletes\n\n",
          stats.inserts, stats.lookups, stats.deletes);

   printf("Average per operation (timer overhead %.1f ns removed):\n", overhead * 1e9);
   printf("\tInsert: %8.1f ns\n", per_op(stats.insert_t, stats.inserts, overhead) * 1e9);
   printf("\tLookup: %8.1f ns\n", per_op(stats.lookup_t, stats.lookups, overhead) * 1e9);
   printf("\tDelete: %8.1f ns\n", per_op(stats.delete_t, stats.deletes, overhead) * 1e9);
   printf("average tick: %.3f us of a %.3f ms budget, worst %.3f us\n\n",
          tick_avg * 1e6, 1e3 / TICK_RATE, ElapsedTime(stats.worst_tick) * 1e6);

   printf("table: evictions %" PRIu64 ", sent to the redundant array %" PRIu64
          " (via chain %" PRIu64 ", via lifetime %" PRIu64 "), lost %" PRIu64 "\n",
          table.evictions, table.to_array_via_chain + table.to_array_via_lifetime,
          table.to_array_via_chain, table.to_array_via_lifetime, table.lost);
   printf("redundant array: peak %d, answered %" PRIu64 " lookups (%.2f%%)\n",
          table.peak_redundant, stats.array_hits,
          100.0 * (double)stats.array_hits / (double)stats.lookups);
   printf("missed lookups: %" PRIu64 " of players leaving that tick, "
          "%" PRIu64 " of players not leaving\n",
          stats.leaver_misses, stats.in_transit);
   printf("rows found that belong to a different session id: %" PRIu64 "\n", stats.wrong_rows);

   table_free(&table);
   return 0;
}
