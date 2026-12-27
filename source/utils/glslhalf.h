#pragma once
#include <stddef.h>
/* A fragment shader's text with half precision colours (malloc'd, *len updated), NULL: leave it as it is. */
char *glsl_half(const char *src, size_t *len);
