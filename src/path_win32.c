#include "rice/path.h"

#include <stdio.h>
#include <wchar.h>

void rice_path_join(wchar_t *out, size_t cap, const wchar_t *base,
                    const wchar_t *name)
{
    size_t len;

    if (cap == 0)
        return;
    len = wcslen(base);
    if (len && base[len - 1] == L'\\')
        _snwprintf(out, cap, L"%ls%ls", base, name);
    else
        _snwprintf(out, cap, L"%ls\\%ls", base, name);
    out[cap - 1] = 0;
}
