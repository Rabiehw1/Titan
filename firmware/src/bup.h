/* Titan's backup memory (save game) library; see bup.c. */
#ifndef TITAN_BUP_H
#define TITAN_BUP_H
/* Formats a blank internal backup RAM and installs the library pointers at
 * 0x06000354 and 0x06000358. Call after the trap slots are filled. */
void titan_bup_setup(void);
#endif
