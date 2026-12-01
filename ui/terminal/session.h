#ifndef WUWAOS_TERMINAL_SESSION_H
#define WUWAOS_TERMINAL_SESSION_H

#include "kernel/io/tty.h"
#include "ui/terminal/vt.h"

typedef struct {
    TerminalModel model;
    TtyId tty;
} TerminalSession;

int terminal_session_open(TerminalSession *session, TtyOutputConsumer consumer, void *context);
void terminal_session_close(TerminalSession *session);
int terminal_session_reap(TerminalSession *session);
void terminal_session_input(TerminalSession *session, const unsigned char *bytes, size_t length);
int terminal_session_output(TerminalSession *session, TtyId id, const unsigned char *bytes, size_t length);

#endif
