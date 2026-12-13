#ifndef BFPP_PLATFORM_H
#define BFPP_PLATFORM_H

#include "common.h"

void set_binary_mode(FILE *stream);
int same_file(const char *a, const char *b);
double now_seconds(void);

#endif
