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

// Returns error numbers without setting errno

#define PTHREAD_STACK_SIZE (64 * 1024)

typedef struct pthread *pthread_t;

int pthread_create(pthread_t *thread, void *(*start)(void *), void *arg);

__attribute__((noreturn)) void pthread_exit(void *value);

// Join once, main thread cannot be joined
int pthread_join(pthread_t thread, void **value);

// The calling thread. The main thread has one too.
pthread_t pthread_self(void);
