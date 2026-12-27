#include "spoken_time.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

/* Exact phrases, not keyword matching: never steal timers, foreign zones,
 * negations, quoted questions or compound requests from the model. */
enum le_clock_intent le_clock_intent_parse(const char *text)
{
    static const struct { const char *text; enum le_clock_intent kind; } phrases[] = {
        {"what time is it", LE_CLOCK_INTENT_TIME},
        {"what is the time", LE_CLOCK_INTENT_TIME},
        {"whats the time", LE_CLOCK_INTENT_TIME},
        {"what is the current time", LE_CLOCK_INTENT_TIME},
        {"tell me the time", LE_CLOCK_INTENT_TIME},
        {"can you tell me the time", LE_CLOCK_INTENT_TIME},
        {"whats the current time", LE_CLOCK_INTENT_TIME},
        {"whats the local time", LE_CLOCK_INTENT_TIME},
        {"what time is it now", LE_CLOCK_INTENT_TIME},
        {"what is the local time", LE_CLOCK_INTENT_TIME},
        {"what is the date", LE_CLOCK_INTENT_DATE},
        {"whats the date", LE_CLOCK_INTENT_DATE},
        {"what is todays date", LE_CLOCK_INTENT_DATE},
        {"whats todays date", LE_CLOCK_INTENT_DATE},
        {"what date is it", LE_CLOCK_INTENT_DATE},
        {"what day is it", LE_CLOCK_INTENT_DATE},
        {"what day is it today", LE_CLOCK_INTENT_DATE},
        {"what is the date today", LE_CLOCK_INTENT_DATE},
        {"what is the time and date", LE_CLOCK_INTENT_DATETIME},
        {"what is the date and time", LE_CLOCK_INTENT_DATETIME},
        {"whats the date and time", LE_CLOCK_INTENT_DATETIME},
        {"whats the time and date", LE_CLOCK_INTENT_DATETIME},
        {"tell me the date and time", LE_CLOCK_INTENT_DATETIME}
    };
    char normalized[192];
    char *p;
    size_t used = 0, i;

    if (!text || strlen(text) >= sizeof(normalized))
        return LE_CLOCK_INTENT_NONE;
    for (i = 0; text[i]; ++i) {
        unsigned char ch = (unsigned char)text[i];
        /* Only contractions/possessives may lose an apostrophe. Removing
         * quotation marks would turn a quoted question into a local action. */
        if (ch == '\'') {
            if (!i || !isalpha((unsigned char)text[i - 1]) ||
                !isalpha((unsigned char)text[i + 1]))
                return LE_CLOCK_INTENT_NONE;
            continue;
        }
        if (!strncmp(text + i, "\xe2\x80\x99", 3)) {
            if (!i || !isalpha((unsigned char)text[i - 1]) ||
                !isalpha((unsigned char)text[i + 3]))
                return LE_CLOCK_INTENT_NONE;
            i += 2;
            continue;
        }
        if (isspace(ch) || ch == ',' || ch == '?' || ch == '!' || ch == '.') {
            if (used && normalized[used - 1] != ' ')
                normalized[used++] = ' ';
        } else {
            normalized[used++] = (char)tolower(ch);
        }
    }
    if (used && normalized[used - 1] == ' ')
        --used;
    normalized[used] = '\0';
    p = normalized;
    if (!strncmp(p, "alexa ", 6))
        p += 6;
    if (!strncmp(p, "please ", 7))
        p += 7;
    used = strlen(p);
    if (used >= 7 && !strcmp(p + used - 7, " please"))
        p[used - 7] = '\0';
    for (i = 0; i < sizeof(phrases) / sizeof(phrases[0]); ++i)
        if (!strcmp(p, phrases[i].text))
            return phrases[i].kind;
    return LE_CLOCK_INTENT_NONE;
}

void le_clock_intent_speech(char *out, size_t size, enum le_clock_intent intent,
                            const struct tm *tm, int twelve_hour)
{
    char when[96], date[64];
    const char *clock;

    if (!out || !size)
        return;
    out[0] = '\0';
    if (!tm || intent == LE_CLOCK_INTENT_NONE)
        return;
    le_spoken_time(when, sizeof(when), tm, twelve_hour);
    clock = strchr(when, ',');
    if (!clock || !strftime(date, sizeof(date), "%A %e %B %Y", tm))
        return;
    if (intent == LE_CLOCK_INTENT_TIME)
        (void)snprintf(out, size, "It is %s.", clock + 2);
    else if (intent == LE_CLOCK_INTENT_DATE)
        (void)snprintf(out, size, "Today is %s.", date);
    else if (intent == LE_CLOCK_INTENT_DATETIME)
        (void)snprintf(out, size, "It is %s, %s.", date, clock + 2);
}

int le_clock_format_valid(const char *value)
{
    return value && (!strcmp(value, "12") || !strcmp(value, "24"));
}

int le_clock_format_twelve_hour(const char *value)
{
    return !(value && !strcmp(value, "24"));
}

void le_spoken_time(char *out, size_t size, const struct tm *tm,
                    int twelve_hour)
{
    char date[48] = "";

    if (!out || size == 0)
        return;
    out[0] = '\0';
    if (!tm)
        return;
    (void)strftime(date, sizeof(date), "%A %e %B", tm);
    if (!twelve_hour) {
        (void)snprintf(out, size, "%s, %02d:%02d",
                       date, tm->tm_hour, tm->tm_min);
        return;
    }
    /*
     * strftime's %I would zero-pad, and "01:57 PM" read aloud is wrong, so the
     * hour is formatted by hand. Midnight and noon are the cases a plain
     * hour % 12 gets wrong: both must say twelve, not zero.
     */
    {
        int hour = tm->tm_hour % 12;

        if (hour == 0)
            hour = 12;
        (void)snprintf(out, size, "%s, %d:%02d %s", date, hour, tm->tm_min,
                       tm->tm_hour < 12 ? "AM" : "PM");
    }
}
