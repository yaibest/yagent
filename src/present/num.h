/* Numbers out of JSON someone else wrote (a CLI's output, what a database kept): any double may come, and one out of an
 * integer's range is undefined to convert. Past what anything here counts (1e15) it is 0, as one that is not there. */
#ifndef YA_PRESENT_NUM_H
#define YA_PRESENT_NUM_H
#include <yyjson.h>
#include <stdint.h>

static inline int64_t ya_num(yyjson_val *v) {
    double n = yyjson_get_num(v);   /* (0 for what is no number) */
    return n > -1e15 && n < 1e15 ? (int64_t)n : 0;
}
static inline int ya_int(yyjson_val *v) { return (int)(uint32_t)ya_num(v); }   /* its low 32 bits: an exit code of Windows' (0xC0000005) stays told apart from 0 */
#endif
