#include "debug.h"
#include "titan.h"

#define LOG_LENGTH ((volatile uint32_t *)UNCACHED(0x002FC000u))
#define LOG_TEXT   ((volatile char *)UNCACHED(0x002FC004u))
#define LOG_MAX    0x3FFCu

static int enabled;

void log_enable(int on)
{
    enabled = on;
    if (on) {
        *LOG_LENGTH = 0;
    }
}

static void put(char c)
{
    if (!enabled) {
        return;
    }
    const uint32_t n = *LOG_LENGTH;
    if (n < LOG_MAX) {
        LOG_TEXT[n] = c;
        *LOG_LENGTH = n + 1;
    }
}

void log_text(const char *s)
{
    while (*s) {
        put(*s++);
    }
}

void log_hex(uint32_t value)
{
    static const char digits[] = "0123456789ABCDEF";
    for (int shift = 28; shift >= 0; shift -= 4) {
        put(digits[(value >> shift) & 15]);
    }
}

void log_line(const char *s)
{
    log_text(s);
    put('\n');
}

void log_value(const char *label, uint32_t value)
{
    log_text(label);
    log_text(" ");
    log_hex(value);
    put('\n');
}
