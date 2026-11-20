/*
 definition file for code used in the simulation
*/

struct playerTag{
   void* session_id;      // pointer to session id
   int ev_count = 0;          // eviction count
};
