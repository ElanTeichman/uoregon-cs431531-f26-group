/*
 definition file for code used in the simulation
*/
#ifndef APP_H
#define APP_H

#include <stdint.h>


struct playerTag{
   uint64_t session_id; 
   int ev_count;          // eviction count
};

#endif
