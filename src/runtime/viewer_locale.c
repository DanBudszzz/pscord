// PSCord - Fixed C locale queries required by the pinned video library's iconv.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: GPL-3.0-or-later

#include <langinfo.h>
#include <stdlib.h>

// The title never changes its C locale. These ABI calls are absent from the
// PS5 title libc; codec metadata does not need a system locale service.
char *nl_langinfo(nl_item item)
{
    static char codeset[] = "US-ASCII";
    static char empty[] = "";
    return item == CODESET ? codeset : empty;
}

int ___mb_cur_max(void)
{
    return 1;
}
