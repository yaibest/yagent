/* What the host gives the JSON-RPC transport (acp.h), in a file of its own: a test that links its own stand-in for
 * acp.c (ycode's fuzz targets: fake_rpc.c) sets these without pulling the real transport in beside it. */
#include "rpc/acp.h"

size_t (*ya_rpc_backlog)(void);
