/* SPDX-License-Identifier: MIT */
#ifndef T_SELECT_H
#define T_SELECT_H

#include <limits.h>
#include <string.h>

/* Record a match at dispatch, without maintaining a second case list. */
static inline int
t_select_case(const char *only, const char *name, int *matched)
{
   if (!only) return 1;
   if (strcmp(only, name)) return 0;
   *matched = 1;
   return 1;
}

/* A malformed count must not turn a requested run into zero iterations. */
static inline int
t_positive_count(const char *arg)
{
   int n = 0;
   for (; *arg; arg++) {
      if (*arg < '0' || *arg > '9') return 0;
      int digit = *arg - '0';
      if (n > (INT_MAX - digit) / 10) return 0;
      n = n * 10 + digit;
   }
   return n;
}
#endif
