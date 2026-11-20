#include <inttypes.h>
#include <stdint.h>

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
 
    if (id == 0) id = 1;
 
    return id;

}


uint64_t mySID = generate_session_id(); 


struct playerTag myPT ;
myPT.session_id = (void*)mySID;
