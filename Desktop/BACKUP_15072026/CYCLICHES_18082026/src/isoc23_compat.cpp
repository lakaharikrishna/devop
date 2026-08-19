// Compatibility wrappers for missing __isoc23_* symbols
// These forward to the standard C library functions available on the system.
#include <cstdlib>
#include <cstdarg>
#include <cstdio>

extern "C" {
long int __isoc23_strtol(const char *nptr, char **endptr, int base)
{
    return strtol(nptr, endptr, base);
}

unsigned long __isoc23_strtoul(const char *nptr, char **endptr, int base)
{
    return strtoul(nptr, endptr, base);
}

long long __isoc23_strtoll(const char *nptr, char **endptr, int base)
{
    return strtoll(nptr, endptr, base);
}

unsigned long long __isoc23_strtoull(const char *nptr, char **endptr, int base)
{
    return strtoull(nptr, endptr, base);
}

int __isoc23_sscanf(const char *str, const char *format, ...)
{
    int ret;
    va_list ap;
    va_start(ap, format);
    ret = vsscanf(str, format, ap);
    va_end(ap);
    return ret;
}
}
