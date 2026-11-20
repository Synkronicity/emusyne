#pragma once
// The program's console output, kept in a file beside the settings too: from start() on, stdout and stderr
// each write into a pipe, and a thread copies what comes through to the console the stream had before and to
// the log. Streams that wrote to one file (a terminal, or one file for both) share a pipe, so their lines keep
// their order.

#include <string>

namespace console_log {
// Once, before anything is written that the log should hold. False where the streams cannot be redirected:
// they write to the console alone, as before.
bool start();
// The folder the log goes in (the settings folder): emusyne-log.txt there, the last run's kept as
// emusyne-log.old.txt. What the streams wrote before goes in too.
void open(const std::string &folder);
// This run's log and the last run's: empty before open(), or where the log could not be written.
std::string path();
std::string old_path();
// What this run's log holds now, with what the streams wrote until now (it waits a moment for the copying
// to take that from the pipe).
std::string contents();
}
