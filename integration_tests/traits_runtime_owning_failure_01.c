#include <stdlib.h>

int failure_mode(void)
{
    const char* setting = getenv("LFORTRAN_TEST_FAILURE_MODE");
    return setting ? atoi(setting) : 0;
}
