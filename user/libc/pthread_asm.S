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

// The parts of pthreads that have to be assembly (see pthread.c)

        .text

// Child resumes on aligned stack, RAX zero
        .global __clone3
__clone3:
        mov %rdx, %r8           // Preserve across syscall
        mov %rcx, %r9
        mov $435, %eax          // clone3
        syscall
        test %rax, %rax
        jnz 1f
        mov %r9, %rdi           // the new thread
        call *%r8
        ud2
1:
        ret

// FS base points to struct pthread
        .global pthread_self
pthread_self:
        rdfsbase %rax
        ret

        .section .note.GNU-stack,"",@progbits
