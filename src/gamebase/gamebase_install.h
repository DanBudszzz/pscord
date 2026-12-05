/* PSCord - installs the Game Base Hermes hook into SceShellUI.
 * Copyright (C) 2026 Desstann
 * SPDX-License-Identifier: MIT
 *
 * The ptrace/gadget helpers follow ps5-discord-ng's src/main.c (MIT, Copyright
 * (c) 2026 geodox) and this project's payload/party-audio-pump.c.
 */
#ifndef GAMEBASE_INSTALL_H
#define GAMEBASE_INSTALL_H

#include <sys/types.h>

#ifdef __cplusplus
extern "C"
{
#endif
    /* Install the evaluateJavaScript hook while SceShellUI is stopped. Returns 0
     * when the hook is in place (or was already), -1 when the target or one of its
     * modules could not be reached. */
    int gamebase_install(pid_t shell_pid);

    /* Service one pending HBC patch request from the hook. Safe while SceShellUI
     * runs (it never attaches); cheap when nothing is pending. */
    void gamebase_poll(pid_t shell_pid);

    /* Forget the cave/destination addresses after SceShellUI respawns. */
    void gamebase_reset(void);

#ifdef __cplusplus
}
#endif

#endif
