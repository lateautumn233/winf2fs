// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Test program run straight from the f2fs volume. It imports helper.dll (same directory), so both an
 * executable and a DLL image are mapped from f2fs. Prints one line and exits with 42 on success.
 */
#include <windows.h>
#include <stdio.h>

__declspec(dllimport) const char *helper_greeting(void);
__declspec(dllimport) int helper_sum(int n);

int main(void)
{
    WCHAR self[MAX_PATH];
    int sum = helper_sum(4);     /* (1+0)+(2+1)+(3+2)+(0+3) = 12 */

    GetModuleFileNameW(NULL, self, MAX_PATH);
    printf("hello.exe: %s, sum %d, image %ls\n", helper_greeting(), sum, self);
    return sum == 12 ? 42 : 1;
}
