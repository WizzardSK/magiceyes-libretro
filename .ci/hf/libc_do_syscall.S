/* glibc 2.13+ armhf's Thumb-2 syscall helper (GLIBC_PRIVATE), referenced from the Wheezy armhf
   nonshared archives our hard-float SDL stand-in links: the N9's glibc 2.10 has none, so keep a
   hidden copy here. The syscall number arrives in ip. */
	.syntax unified
	.arm
	.text
	.globl __libc_do_syscall
	.hidden __libc_do_syscall
	.type __libc_do_syscall, %function
__libc_do_syscall:
	push {r7, lr}
	mov r7, ip
	svc 0
	pop {r7, pc}
	.size __libc_do_syscall, .-__libc_do_syscall
	.section .note.GNU-stack,"",%progbits
