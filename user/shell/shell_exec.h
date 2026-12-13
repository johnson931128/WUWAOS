#ifndef WUWAOS_SHELL_EXEC_H
#define WUWAOS_SHELL_EXEC_H

#define SHELL_LINE_BYTES 128

int shell_word_equal(const char *left, const char *right);

/* Returns 1 when an echo/cat command or shell operator was handled. */
int shell_exec_line(char *line);

#endif
