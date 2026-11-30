#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include "app.h"
#include <stdint.h>


/*

Generate a session id for a player 

In a real game server this would likely be
built from an ip or mac address or some
combination. But that is a decision of the 
application. 

Here we use thread safe rand with a mask
to shape a simulated work version.

*/
 
uint64_t generate_session_id(void){
 
    // create 16 bit building blocks
    uint64_t p1 = (uint64_t)(rand() & 0xFFFF);
    uint64_t p2 = (uint64_t)(rand() & 0xFFFF);
    uint64_t p3 = (uint64_t)(rand() & 0xFFFF);
    uint64_t p4 = (uint64_t)(rand() & 0xFFFF);
 
    // stitch the 16-bit chunks into one 64 bit session ID
    // p1 is the most significant block and p4 the least.
    uint64_t id = (p1 << 48) | (p2 << 32) | (p3 << 16) | p4;
 
    if (id == 0) id = 1;
 
    return id;

}

/* 

For a game like CS2 where inputs are registered quickly,
an insertion of a player may include information
such as:

NetworkID : tag for where information is coming from
TableIndex : regardless of the structure that stores
             this player and its attributes, there is
             a direct link
Player : the list of attributes relevant to the 3D 
         space that the user is meant to shape

among others. I have not been able to find detailed
explanations of the inner workings of CS2's dedicated
servers. 

Nonetheless, using a lookup operation and cuckoo
algorithm to find and populate results to players
may be an interesting juxtaposition when measuring
latency results between my implementation and 
modern game servers. Which is why I chose to 
give the player information about itself and nothing
else. 

*/

struct playerTag init_player(){
    struct playerTag player;
    player.session_id = generate_session_id(); 
    player.ev_count = 0;
    return player;
}


struct playerTag* generate_pt_array(int size){

    struct playerTag* player_array = malloc(size * 
                               sizeof(struct playerTag));

    if (player_array == NULL) return NULL;

 //   #pragma omp parallel for
    for (int i = 0; i < size; i++){
        player_array[i] = init_player();
    }
    return player_array;
}


/*
int main(){

    int num_elements = 100000;
    struct playerTag* player_array = generate_pt_array(num_elements);
    if (player_array == NULL){
        return 1;
    }
    
    for (int i = 0; i < num_elements; i++){
        printf("Player array value: %" PRIu64 "\n", 
                       player_array[i].session_id);
    }

    free(player_array);

    return 0;

}
*/
