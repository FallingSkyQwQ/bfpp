#include "bfpp/platform.h"
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#endif

int same_file(const char *a, const char *b)
{
    if (!strcmp(a, b)) return 1;
#ifdef _WIN32
    HANDLE ha = CreateFileA(a, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    HANDLE hb = CreateFileA(b, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    BY_HANDLE_FILE_INFORMATION ia, ib;
    int same = ha != INVALID_HANDLE_VALUE && hb != INVALID_HANDLE_VALUE &&
               GetFileInformationByHandle(ha, &ia) && GetFileInformationByHandle(hb, &ib) &&
               ia.dwVolumeSerialNumber == ib.dwVolumeSerialNumber &&
               ia.nFileIndexHigh == ib.nFileIndexHigh && ia.nFileIndexLow == ib.nFileIndexLow;
    if (ha != INVALID_HANDLE_VALUE) CloseHandle(ha);
    if (hb != INVALID_HANDLE_VALUE) CloseHandle(hb);
    return same;
#else
    struct stat sa, sb;
    return stat(a, &sa) == 0 && stat(b, &sb) == 0 &&
           sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
#endif
}

double now_seconds(void)
{
    struct timespec ts;
#ifdef _WIN32
    LARGE_INTEGER counter, frequency;
    if (QueryPerformanceFrequency(&frequency) && QueryPerformanceCounter(&counter))
        return (double)counter.QuadPart / (double)frequency.QuadPart;
#elif defined(CLOCK_MONOTONIC)
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
#endif
    if (timespec_get(&ts, TIME_UTC) != TIME_UTC) return 0.0;
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

void set_binary_mode(FILE *stream)
{
#ifdef _WIN32
    if (_setmode(_fileno(stream), _O_BINARY) < 0)
        compile_error(0, "cannot set binary stream mode");
#else
    (void)stream;
#endif
}
