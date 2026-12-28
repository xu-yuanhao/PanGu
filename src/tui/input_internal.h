#pragma once
#include <pangu/tui/buffer.h>
#include <pangu/tui/terminal.h>

/* Reader thread only, during the current sequence callback. */
int pg_buffer_more_text(const pangu_tui_buffer *buffer);
int pg_terminal_more_text(const pangu_tui_terminal *terminal);
