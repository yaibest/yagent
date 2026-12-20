/* Inside the codecs (llm_codec.c, llm_chat.c, llm_messages.c): the helpers they share. Not for other files. */
#ifndef YA_LLM_CODEC_H
#define YA_LLM_CODEC_H

#include "llm/llm.h"
#include <yyjson.h>

void ya_llm_say(ya_llm_dec *d, ya_llm_fn fn, void *u, ya_llm_event *e);   /* nothing after DONE or ERROR */
void ya_llm_say_text(ya_llm_dec *d, ya_llm_fn fn, void *u, int kind, const char *s, size_t n);
void ya_llm_fail(ya_llm_dec *d, ya_llm_fn fn, void *u, int err, const char *why);
int ya_llm_tool_slot(ya_llm_dec *d, int index, bool make);   /* -1: none (or no room) */
bool ya_llm_tool_args(ya_llm_dec *d, ya_llm_fn fn, void *u, int slot, const char *s, size_t n);   /* false: too long (failed) */
void ya_llm_tool_end(ya_llm_dec *d, ya_llm_fn fn, void *u, int slot);
void ya_llm_tools_end(ya_llm_dec *d, ya_llm_fn fn, void *u);
void ya_llm_finish(ya_llm_dec *d, ya_llm_fn fn, void *u);   /* the open tool calls ended, then DONE */
int64_t ya_llm_jint(yyjson_val *o, const char *key);
int ya_llm_jindex(yyjson_val *o, const char *key, int dflt);   /* a place 0..10^6, else -1 (dflt when absent) */
const char *ya_llm_jstr(yyjson_val *o, const char *key, size_t *n);

void ya_llm_chat_event(ya_llm_dec *d, yyjson_val *root, ya_llm_fn fn, void *u);
void ya_llm_chat_whole(ya_llm_dec *d, yyjson_val *root, ya_llm_fn fn, void *u);
void ya_llm_messages_event(ya_llm_dec *d, const char *ev, size_t nev, yyjson_val *root, ya_llm_fn fn, void *u);
void ya_llm_messages_whole(ya_llm_dec *d, yyjson_val *root, ya_llm_fn fn, void *u);

#endif
