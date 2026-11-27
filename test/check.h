// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The host tests' checks. Each test binary defines the counters.

#ifndef CHECK_H
#define CHECK_H

#include <stdio.h>

extern int failures;
extern int checks;
extern const char *current;

#define CHECK(cond)                                                          \
    do {                                                                     \
        checks++;                                                            \
        if (!(cond)) {                                                       \
            failures++;                                                      \
            printf("FAIL %s:%d %s: %s\n", __FILE__, __LINE__, current, #cond); \
        }                                                                    \
    } while (0)

#define RUN(fn)        \
    do {               \
        current = #fn; \
        fn();          \
    } while (0)

#endif
