#include "ui/terminal/session.h"
#include "kernel/proc/terminal_service.h"

static void feed_text(TerminalModel *model, const char *text) {
    while (*text) terminal_model_feed(model, (unsigned char)*text++);
}

int terminal_session_open(TerminalSession *session, TtyOutputConsumer consumer, void *context) {
    terminal_model_init(&session->model);
    feed_text(&session->model, "WUWAOS Terminal\n");

    TtyId id = TTY_ID_INVALID;
    if (process_start_gui_terminal(consumer, context, &id) < 0) {
        feed_text(&session->model, "Unable to start shell: process table or memory is full.\n");
        return 0;
    }
    session->tty = id;
    return 1;
}

void terminal_session_close(TerminalSession *session) {
    if (!session->tty) return;
    (void)tty_session_close(session->tty);
    tty_release(session->tty);
    session->tty = TTY_ID_INVALID;
}

int terminal_session_reap(TerminalSession *session) {
    if (!session->tty || tty_session_active(session->tty)) return 0;
    tty_release(session->tty);
    session->tty = TTY_ID_INVALID;
    return 1;
}

void terminal_session_input(TerminalSession *session, const unsigned char *bytes, size_t length) {
    if (session->tty && length) (void)tty_input_push(session->tty, bytes, length);
}

int terminal_session_output(TerminalSession *session, TtyId id, const unsigned char *bytes, size_t length) {
    if (!session->tty || id != session->tty || !bytes) return 0;
    for (size_t i = 0; i < length; ++i) terminal_model_feed(&session->model, bytes[i]);
    return 1;
}
