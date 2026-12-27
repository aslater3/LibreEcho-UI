#ifndef LE_TTS_BOUNDARIES_H
#define LE_TTS_BOUNDARIES_H
#include <ctype.h>
#include <string.h>
#include <strings.h>

/* A period is deliberately ambiguous after short words, numbers, dotted
 * tokens and common titles/abbreviations. Under-segmentation is preferable to
 * speaking a decimal, initial, URL or abbreviation as separate requests. */
static inline int natural_period(const char *text, size_t start, size_t at)
{
    static const char *const abbreviations[] = {
        "mrs", "prof", "dr", "mr", "ms", "sr", "jr", "etc", "vs",
        "approx", "dept", "fig", "inc", "ltd", "st", "no"
    };
    size_t word = at, i, length;
    while (word > start && !isspace((unsigned char)text[word - 1]))
        --word;
    length = at - word;
    if (length <= 2 || !isalpha((unsigned char)text[at - 1]))
        return 0;
    for (i = word; i < at; ++i)
        if (text[i] == '.' || text[i] == '/' || text[i] == '@')
            return 0;
    for (i = 0; i < sizeof(abbreviations) / sizeof(abbreviations[0]); ++i)
        if (strlen(abbreviations[i]) == length &&
            !strncasecmp(text + word, abbreviations[i], length))
            return 0;
    return 1;
}
#endif
