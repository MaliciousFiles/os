/* Copyright (C) 2026 Ahmed Gheith and contributors.
 *
 * Use restricted to classroom projects.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY
 * SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION
 * OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN
 * CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#pragma once

#include <stddef.h>

#define EXIT_SUCCESS 0
#define EXIT_FAILURE 1
#define RUNNNING_CLASSICBE 0
// The heap: a bump allocator over a fixed arena (HEAP_SIZE bytes, in .bss).
// Blocks are 16-byte aligned, free() gives nothing back. Returns NULL (errno
// ENOMEM) once the arena is used up. The bump is atomic, threads share the
// heap.

// for the classicube demo, adding a few powers so it doesn't run out lol
#if RUNNNING_CLASSICBE
  #define HEAP_SIZE (1 << 26)
#else
  #define HEAP_SIZE (1 << 20)
#endif

void *malloc(size_t size);
void *calloc(size_t n, size_t size);
void free(void *p);

// No atexit handlers or buffered output to flush: the same as _exit
__attribute__((noreturn)) void exit(int status);
