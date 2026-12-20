/* What the program gave the drivers (driver.h) */
#include "drv/driver.h"

ya_host YA_HOST;

void ya_set_host(const ya_host *h) { YA_HOST = *h; }
