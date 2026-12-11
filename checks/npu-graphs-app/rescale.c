/* Include the chain so the test exercises the same arithmetic as the application. */
#include APP_MAIN
#include <assert.h>

static const int16_t input[] = {INT16_MIN, -4096, -3, -2, -1, 0, 1, 2, 3, 4096, INT16_MAX};
#define ELEMENTS (sizeof(input) / sizeof(input[0]))

static void check(int32_t from, int32_t to, const int16_t expected[ELEMENTS])
{
    int16_t result[ELEMENTS];
    rescale(input, result, ELEMENTS, from, to);
    assert(!memcmp(result, expected, sizeof(result)));
}

int main(void)
{
    static const int16_t left[] = {INT16_MIN, -8192, -6, -4, -2, 0, 2, 4, 6, 8192, INT16_MAX};
    static const int16_t large_left[] = {INT16_MIN, INT16_MIN, INT16_MIN, INT16_MIN, -16384,
                                        0, 16384, INT16_MAX, INT16_MAX, INT16_MAX, INT16_MAX};
    static const int16_t saturated[] = {INT16_MIN, INT16_MIN, INT16_MIN, INT16_MIN, INT16_MIN,
                                        0, INT16_MAX, INT16_MAX, INT16_MAX, INT16_MAX, INT16_MAX};
    static const int16_t half[] = {-16384, -2048, -2, -1, -1, 0, 1, 1, 2, 2048, 16384};
    static const int16_t quarter[] = {-8192, -1024, -1, -1, 0, 0, 0, 1, 1, 1024, 8192};
    static const int16_t last_tie[ELEMENTS] = {-1};
    static const int16_t zero[ELEMENTS] = {0};

    check(INT32_MIN, INT32_MIN, input);
    check(-1, 0, left);
    check(0, 14, large_left);
    check(0, 15, saturated);
    check(0, 16, saturated);
    check(0, 20, saturated);
    check(0, 32, saturated);
    check(INT32_MIN, INT32_MAX, saturated);
    check(1, 0, half);
    check(2, 0, quarter);
    check(16, 0, last_tie);
    check(17, 0, zero);
    check(32, 0, zero);
    check(INT32_MAX, INT32_MIN, zero);
}
