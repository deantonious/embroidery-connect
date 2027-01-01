// mingw's own has no MIN and MAX, which ffconf.h uses.
#pragma once
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
