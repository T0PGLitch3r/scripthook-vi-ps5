#pragma once
#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>
int kernel_get_vmem_protection(pid_t pid, intptr_t addr, size_t len);
intptr_t kernel_dynlib_mapbase_addr(pid_t pid, uint32_t handle);
