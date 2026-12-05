/* Firmware debug log for Titan's test harness (firmware/tools/fwrun.cpp):
 * a length word at 0x002FC000 and text after it, in low work RAM. It is
 * written only while the firmware boots, never once a game runs, and holds
 * only the firmware's own messages. */
#ifndef TITAN_DEBUG_H
#define TITAN_DEBUG_H
#include <stdint.h>

void log_enable(int on);
void log_text(const char *s);
void log_hex(uint32_t value);
void log_line(const char *s);
void log_value(const char *label, uint32_t value);
#endif
