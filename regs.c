/* x86-64: 2M round trips through __xtc_make_fcontext/__xtc_jump_fcontext
 * with every callee-saved register, MXCSR and the x87 control word checked
 * on both sides, the entry alignment checked, a red-zone check, and a
 * timer signal landing on the fiber's stack.  ELF and Mach-O. */
#include <fenv.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <xmmintrin.h>
extern void *__xtc_make_fcontext(void *, size_t, void (*)(void *));
extern void *__xtc_jump_fcontext(void **, void *, void *);
/* jump with every callee-saved register loaded from in[], stored to out[] */
extern void *jump_regs(void **from, void *to, void *tr, const uint64_t *in, uint64_t *out);
#define S_(x) #x
#define S(x) S_(x)
#define U S(__USER_LABEL_PREFIX__)
__asm__(".text\n.globl " U "jump_regs\n" U "jump_regs:\n"
"push %rbx\npush %rbp\npush %r12\npush %r13\npush %r14\npush %r15\npush %r8\n"
"mov 0(%rcx),%rbx\nmov 8(%rcx),%rbp\nmov 16(%rcx),%r12\nmov 24(%rcx),%r13\n"
"mov 32(%rcx),%r14\nmov 40(%rcx),%r15\n"
"call " U "__xtc_jump_fcontext\n"
"pop %r8\nmov %rbx,0(%r8)\nmov %rbp,8(%r8)\nmov %r12,16(%r8)\nmov %r13,24(%r8)\n"
"mov %r14,32(%r8)\nmov %r15,40(%r8)\n"
"pop %r15\npop %r14\npop %r13\npop %r12\npop %rbp\npop %rbx\nret\n");
/* spin n times with a value kept in the 128 bytes below rsp; 1 if it held */
extern int redzone(long n);
__asm__(".globl " U "redzone\n" U "redzone:\nmovabs $0x5ca1ab1e0ddba11,%rax\n"
"mov %rax,-8(%rsp)\nmov %rax,-64(%rsp)\nmov %rax,-128(%rsp)\n"
"1: dec %rdi\njnz 1b\n"
"cmp %rax,-8(%rsp)\njne 2f\ncmp %rax,-64(%rsp)\njne 2f\ncmp %rax,-128(%rsp)\njne 2f\n"
"mov $1,%eax\nret\n2: xor %eax,%eax\nret\n");
/* record rsp and the callee-saved registers fn is entered with */
uint64_t ent[8] = {1}; extern void entry_asm(void *); void entry_c(void *);
__asm__(".globl " U "entry_asm\n" U "entry_asm:\nmov %rsp," U "ent(%rip)\nmov %rbx," U "ent+8(%rip)\n"
"mov %rbp," U "ent+16(%rip)\nmov %r12," U "ent+24(%rip)\nmov %r13," U "ent+32(%rip)\n"
"mov %r14," U "ent+40(%rip)\nmov %r15," U "ent+48(%rip)\n"
"mov (%rsp),%rax\nmov %rax," U "ent+56(%rip)\njmp " U "entry_c\n");
static void *mainc, *fibc; static uint64_t fails; static volatile sig_atomic_t nsig;
#define CHK(c) do { if (!(c)) { if (fails++ < 20) printf("FAIL %s:%d %s\n", __func__, __LINE__, #c); } } while (0)
static uint16_t cw(void) { uint16_t w; __asm__("fnstcw %0" : "=m"(w)); return w; }
static void setcw(uint16_t w) { __asm__("fldcw %0" : : "m"(w)); }
static uint64_t r = 88172645463325252ull; static uint64_t rnd(void) { r ^= r << 13; r ^= r >> 7; r ^= r << 17; return r; }
static char *m; static volatile sig_atomic_t onfib;
static void h(int s) { char c; (void)s; nsig++; if ((uintptr_t)&c - (uintptr_t)m < 65536 + 4096) onfib++; }
#define N 2000000
void entry_c(void *t) {
	uint64_t in[6], out[6]; int i, j; unsigned mx; uint16_t w;
	CHK((uintptr_t)t == 7);
	CHK(_mm_getcsr() == 0x3f80); CHK(cw() == 0x0b7f);	/* the creator's */
	for (i = 0;; i++) {
		for (j = 0; j < 6; j++) in[j] = rnd();
		mx = 0x1f80 | ((i & 3) << 13) | ((i & 4) << 13); w = 0x037f | ((i & 3) << 10);
		if (i % 20000 == 0) { int k = nsig, g; for (g = 0; g < 100 && nsig == k; g++) CHK(redzone(200000)); }
		_mm_setcsr(mx); setcw(w);
		t = jump_regs(&fibc, mainc, (void *)(uintptr_t)(i * 2 + 1), in, out);
		CHK((uintptr_t)t == (uintptr_t)i * 2); CHK(memcmp(in, out, sizeof in) == 0);
		CHK(_mm_getcsr() == mx); CHK(cw() == w);
	}
}
int main(void) {
	size_t sz = 65536; int i, j, off; uint64_t in[6], out[6]; void *t, *c; unsigned mx; uint16_t w;
	struct itimerval it = {{0, 50}, {0, 50}}; struct sigaction sa; uintptr_t top;
	m = mmap(0, sz + 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	mprotect(m, 4096, PROT_NONE);
	memset(&sa, 0, sizeof sa); sa.sa_handler = h; sigaction(SIGALRM, &sa, 0);	/* on the fiber's stack */
	for (off = 0; off < 16; off++) {	/* any stack_top alignment */
		top = (uintptr_t)m + 4096 + sz - off;
		_mm_setcsr(0x3f80); setcw(0x0b7f);
		c = __xtc_make_fcontext((void *)top, sz, entry_asm);
		CHK((uintptr_t)c == (top & ~15ul) - 72); CHK(((uint16_t *)c)[3] == 0);
		_mm_setcsr(0x1f80); setcw(0x037f);
		if (off == 1) setitimer(ITIMER_REAL, &it, 0);
		t = __xtc_jump_fcontext(&mainc, c, (void *)7);
		CHK((uintptr_t)t == 1); CHK(_mm_getcsr() == 0x1f80); CHK(cw() == 0x037f);
		CHK(ent[0] % 16 == 8); CHK(ent[0] == (top & ~15ul) - 8);
		for (j = 1; j < 7; j++) CHK(ent[j] == 0);
		CHK(ent[7] == 0);	/* return address fn sees: ends a backtrace */
		for (i = 0; i < N / 16; i++) {
			for (j = 0; j < 6; j++) in[j] = rnd();
			mx = 0x1f80 | ((i & 3) << 13); w = 0x037f | (((i >> 1) & 3) << 10); _mm_setcsr(mx); setcw(w);
			t = jump_regs(&mainc, fibc, (void *)(uintptr_t)(i * 2), in, out);
			CHK((uintptr_t)t == (uintptr_t)(i + 1) * 2 + 1); CHK(memcmp(in, out, sizeof in) == 0);
			CHK(_mm_getcsr() == mx); CHK(cw() == w);
		}
	}
	memset(&it, 0, sizeof it); setitimer(ITIMER_REAL, &it, 0); _mm_setcsr(0x1f80); setcw(0x037f);
	CHK(nsig > 0); CHK(onfib > 0);
	printf("round trips %d, signals %d (%d on the fiber stack), fails %lu\n", N, (int)nsig, (int)onfib, (unsigned long)fails);
	return fails != 0;
}
