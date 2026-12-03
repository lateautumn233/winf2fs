// SPDX-License-Identifier: GPL-3.0-or-later
/* Test DLL loaded from the f2fs volume by hello.exe through an import (image section + loader). */
#include <windows.h>

/* initialized data and a relocated pointer: the loader must read and fix up these pages */
static const char *const greeting = "helper.dll from f2fs";
static int table[1024] = { 1, 2, 3 };

__declspec(dllexport) const char *helper_greeting(void)
{
    return greeting;
}

__declspec(dllexport) int helper_sum(int n)
{
    int s = 0;
    for (int i = 0; i < n && i < 1024; i++)
        s += table[i] + i;
    return s;
}
