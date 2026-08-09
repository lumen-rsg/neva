#pragma once

struct NevaThread;

int process_may_signal(const struct NevaThread* caller,
                       const struct NevaThread* target);
int process_may_inspect(const struct NevaThread* caller,
                        const struct NevaThread* target);
int process_may_register_name(const struct NevaThread* caller,
                              const char* name);
