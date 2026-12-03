/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_TEST_WAIT_FOR_H
#define LUME_TEST_WAIT_FOR_H

/* The test supplies now_us(), sleep_us() and CHECK(). */
#define WAIT_US 2000000u
#define WAIT_FOR(cond)                                      \
    do {                                                    \
        uint64_t end_ = now_us() + WAIT_US;                  \
        while (!(cond) && now_us() < end_) {                \
            sleep_us(1000);                                 \
        }                                                   \
        CHECK(cond);                                       \
    } while (0)

#endif
