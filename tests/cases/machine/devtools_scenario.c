/*
 * devtools_scenario.c: the scenario of machine.tcc and machine.make
 * (tests/cases/machine.tcc.json and tests/cases/machine.make.json), the
 * installed system compiling programs on itself, as the unprivileged test
 * account at the serial console. Case `compile` compiles and runs a program
 * with tcc, requires each output kind the system cannot run to be refused
 * with its reason, builds two of this project's programs, runs one whose
 * x86-64 code must clear or extend the high half of a 32-bit value, and
 * reads the kernel's trace of missing system calls once the machine has
 * ended. Case `rebuild` builds a program with make, rebuilds what a change
 * needs and nothing else, and does it again after a reboot of the same disk.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "netcase.h"

/* The test account's shell prompt. */
#define PROMPT "$ "

/* What each typed line prints last, whatever it found, so that the next line
 * is typed only once the one before it has ended. */
#define LINE_END "LINE_END"

/* The longest line typed, well below the 4095 bytes of a line the console's
 * line discipline keeps (N_TTY_LINE_MAX in rach2/sys/tty/n_tty.h). */
#define TYPED_MAX 240

/* One attempt, its boot, and what the last line typed printed. */
struct shell {
    struct net_case u;
    struct net_boot b;
    char password[128];
    char *out; /* the console from the typed line to its LINE_END, or NULL */
};

/**
 * Boot the machine as its boot `n` and log in at the console as the test
 * account. Assertion `id` holds when the shell's prompt comes.
 */
static void login(struct shell *s, unsigned n, const char *id)
{
    net_boot(&s->b, &s->u, "fixture", n, NULL);
    net_login(&s->b, "test", s->password, PROMPT);
    net_assert(&s->u, id, 1, "the test account did not log in at the console");
}

/**
 * Type `command` and wait for LINE_END, which the scenario adds after it,
 * and then for the prompt, keeping in `s->out` what the line printed. Each
 * token the command prints is written split in it, `BUILT""IT`, so that the
 * echo of the line is not taken for it. A line longer than TYPED_MAX is a
 * fault of the scenario.
 */
static void type(struct shell *s, const char *command)
{
    char line[TYPED_MAX + 1];

    free(s->out);
    s->out = NULL;
    if (!net_ok(&s->u))
        return;
    if (snprintf(line, sizeof(line), "%s; echo LINE\"\"_END", command) >= (int)sizeof(line)) {
        net_fail(&s->u, "the line is too long for the console: %.60s", command);
        return;
    }
    if (net_command(&s->b, line, LINE_END, &s->out) == ETUDE_OK)
        net_wait(&s->b, PROMPT);
}

/** Report assertion `id`: it holds when the last line printed `token`. */
static void has(struct shell *s, const char *id, const char *token, const char *why)
{
    net_assert(&s->u, id, s->out != NULL && strstr(s->out, token) != NULL, "%s", why);
}

/** Fail the attempt with `why` unless the last line printed `token`, which
 * the lines after it need. */
static void need(struct shell *s, const char *token, const char *why)
{
    if (net_ok(&s->u) && (s->out == NULL || strstr(s->out, token) == NULL))
        net_fail(&s->u, "%s", why);
}

/** Give the number the last line printed after `prefix`, or -1. */
static long number(const struct shell *s, const char *prefix)
{
    return net_number_after(s->out, prefix);
}

/** Type `sync` and require the shell to come back; then end the boot with
 * QMP's quit. Assertion `id` holds when the sync returned. */
static void finish(struct shell *s, const char *id)
{
    struct etude_termination end;
    char *reply = NULL;

    type(s, "sync; echo SYNC\"\"ED");
    has(s, id, "SYNCED", "the boot never finished its lines");
    if (net_ok(&s->u)) {
        if (etude_qmp(s->b.m, "quit", NULL, &reply) != ETUDE_OK ||
            etude_wait_end(s->b.m, &end) != ETUDE_OK)
            net_fail(&s->u, "the boot did not end");
        free(reply);
    }
}

/*
 * The compile case's lines. The program is written with printf, a line at a
 * time, and the refusals each print the status and then what the compiler
 * said, so that both are judged.
 */
static const char hello_line[] =
    "printf '#include <stdio.h>\\nint main(void){printf(\"COMPILED\"\"HERE\\\\n\");"
    "return 0;}\\n' > /tmp/hello.c";
static const char built_line[] = "tcc -static -o /tmp/hello /tmp/hello.c && echo BUILT\"\"IT";
static const char run_line[] = "tcc -run /tmp/hello.c > /tmp/run.out 2>&1; echo RUN\"\"RC=$?; "
                               "cat /tmp/run.out";
static const char shared_line[] = "tcc -shared -o /tmp/lib.so /tmp/hello.c > /tmp/sh.out 2>&1; "
                                  "echo SH\"\"RC=$?; cat /tmp/sh.out";
static const char dynamic_line[] = "tcc -o /tmp/dyn /tmp/hello.c > /tmp/dy.out 2>&1; "
                                   "echo DY\"\"RC=$?; cat /tmp/dy.out";
static const char raw_line[] = "tcc -static -Wl,-oformat=binary -o /tmp/raw /tmp/hello.c > "
                               "/tmp/rw.out 2>&1; echo RW\"\"RC=$?; cat /tmp/rw.out";
static const char leftover_line[] =
    "[ ! -e /tmp/lib.so ] && [ ! -e /tmp/dyn ] && [ ! -e /tmp/raw ] "
    "&& echo NO\"\"LEFTOVERS";
static const char object_line[] = "tcc -c -o /tmp/hello.o /tmp/hello.c && echo OBJECT\"\"OK";
static const char tool_line[] = "tcc -static -o /tmp/cat /src/utils/cat.c && echo TOOL\"\"BUILT";
static const char input_line[] =
    "busybox dd if=/bin/tcc of=/tmp/in.bin bs=1024 count=21 2>/dev/null "
    "&& echo INPUT\"\"MADE";
static const char same_line[] = "/tmp/cat /tmp/in.bin > /tmp/mine.out && busybox cat /tmp/in.bin > "
                                "/tmp/theirs.out && cmp /tmp/mine.out /tmp/theirs.out && "
                                "echo SAME\"\"BYTES";
static const char both_line[] = "/tmp/cat /tmp/in.bin /tmp/hello.c > /tmp/mine2.out && busybox cat "
                                "/tmp/in.bin /tmp/hello.c > /tmp/theirs2.out && cmp /tmp/mine2.out "
                                "/tmp/theirs2.out && echo BOTH\"\"FILES";
static const char units_line[] =
    "tcc -static -o /tmp/ping /src/utils/ping.c /src/utils/resolv.c && "
    "echo TWO\"\"UNITS";

/*
 * A program that reads an unsigned int out of a 64-bit register on x86-64.
 * The conditional expression leaves 0x100000001 in a register, and the cast
 * to unsigned int emits no code there, so a conversion to floating point
 * that read the whole register gave 4294967297 in place of 1. The size of a
 * row of a variable-length array is a size_t, and a pointer to a row steps
 * by it: v steps from the last row of three back one, which an int size
 * scaled in 32 bits moved forward almost 4 GiB, and w steps one row of 2 GiB
 * forward in a mapping that reserves no memory, which an int size read back
 * negative moved backward; the x86-64 step by the size of a pointer gave 16
 * and 8. The i686 program prints the same line but for w, which is 0: musl's
 * mmap refuses a length of PTRDIFF_MAX or more on i386, and there a 32-bit
 * size and an int size step a pointer alike.
 */
static const char wide1_line[] =
    "printf '#include <stdio.h>\\n#include <sys/mman.h>\\ntypedef unsigned long long u64;\\n"
    "double d(u64 a,int c){return (unsigned)(c?a:0);}\\n' > /tmp/wide.c";
static const char wide2_line[] = "printf 'float f(u64 a,int c){return (unsigned)(c?a:0);}\\n"
                                 "long double l(u64 a,int c){return (unsigned)(c?a:0);}\\n' >> "
                                 "/tmp/wide.c";
static const char wide3_line[] = "printf 'long v(int n,int i){int a[3][n];int(*p)[n]=a+2;"
                                 "return (char*)(p+i)-(char*)a;}\\n' >> /tmp/wide.c";
static const char wide4_line[] = "printf 'unsigned long w(unsigned n){char*m=mmap(0,n,PROT_NONE,"
                                 "MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE,-1,0);' >> /tmp/wide.c";
static const char wide5_line[] =
    "printf 'char(*p)[n]=(void*)m;if(m==MAP_FAILED)return 0;"
    "return (unsigned long)(p+1)-(unsigned long)m;}\\n' >> /tmp/wide.c";
static const char wide6_line[] =
    "printf 'int main(void){u64 a=0x100000001ULL;printf(\"WIDE\"\"NED %%lld %%lld %%lld "
    "%%ld %%lu\\\\n\",(long long)d(a,1),(long long)f(a,1),(long long)l(a,1),v(3,-1),"
    "w(0x80000000u));"
    "return 0;}\\n' >> /tmp/wide.c";
static const char wide_built_line[] = "tcc -static -o /tmp/wide /tmp/wide.c && echo WIDE\"\"BUILT";

/*
 * A program whose array parameters are sized by earlier parameters, as C99
 * allows: f sums int a[n]; g weights the rows of int a[n][m] and adds
 * sizeof a[0], the row's 12 bytes, which a[i][j] steps by; h is declared
 * with int a[*] before main calls it and defined after with int a[n].
 * GCC's program prints VLAPARAM 46 3612 40 on both targets. TinyCC 0.9.27
 * stopped at f with 'n' undeclared.
 */
static const char vla1_line[] =
    "printf '#include <stdio.h>\\nlong f(int n,int a[n]){long s=0;int i;"
    "for(i=0;i<n;i++)s+=a[i];return s;}\\n' > /tmp/vparm.c";
static const char vla2_line[] = "printf 'long g(int n,int m,int a[n][m]){long s=0;int i,j;"
                                "for(i=0;i<n;i++)for(j=0;j<m;j++)' >> /tmp/vparm.c";
static const char vla3_line[] = "printf 's+=a[i][j]*(i+1);return s*100+sizeof a[0];}\\n"
                                "void h(int n,int a[*]);\\n' >> /tmp/vparm.c";
static const char vla4_line[] = "printf 'int main(void){int x[4]={1,2,3,4};"
                                "int y[2][3]={{1,2,3},{4,5,6}};h(4,x);' >> /tmp/vparm.c";
static const char vla5_line[] = "printf 'printf(\"VLA\"\"PARAM %%ld %%ld %%d\\\\n\",f(4,x),"
                                "g(2,3,y),x[3]);return 0;}\\n' >> /tmp/vparm.c";
static const char vla6_line[] = "printf 'void h(int n,int a[n]){a[n-1]=n*10;}\\n' >> /tmp/vparm.c";
static const char vla_built_line[] = "tcc -static -o /tmp/vparm /tmp/vparm.c && echo VLA\"\"BUILT";

/*
 * Array parameters whose bounds are harder: f's bound (k++, 3) folds to 3
 * but must still increment k on entry; g's bound n is the global, 3, since
 * the parameter n comes after it; t's 3 is a constant bound inside a row of
 * variable length, int a[][3][k], whose sizeof a[0] is 48 for k of 4; and r
 * is an old-style definition whose declaration list sizes int a[k][m] by
 * the parameters declared before it. GCC's program prints VLABOUNDS 6 1207
 * 48 9 1205 on both targets. A [*] in a definition is refused, as GCC does.
 */
static const char bound1_line[] =
    "printf '#include <stdio.h>\\nint n=3;\\nint f(int k,int a[(k++,3)]){return k;}\\n' "
    "> /tmp/vbound.c";
static const char bound2_line[] = "printf 'int g(int a[][n],int n){return sizeof a[0]*100+n;}\\n"
                                  "long t(int k,int a[][3][k]){a[1][2][k-1]=9;' >> /tmp/vbound.c";
static const char bound3_line[] =
    "printf 'return sizeof a[0];}\\nlong r(k,m,a)int k,m;"
    "int a[k][m];{return sizeof a[0]*100+a[1][2];}\\n' >> /tmp/vbound.c";
static const char bound4_line[] =
    "printf 'int main(void){int x[3],y[2][3]={{0}},z[2][3][4]={{{0}}};"
    "long s;y[1][2]=5;s=t(4,z);\\n' >> /tmp/vbound.c";
static const char bound5_line[] =
    "printf 'printf(\"VLA\"\"BOUNDS %%d %%d %%ld %%d %%ld\\\\n\",f(5,x),g(y,7),s,"
    "z[1][2][3],r(2,3,y));return 0;}\\n' >> /tmp/vbound.c";
static const char bound_built_line[] =
    "tcc -static -o /tmp/vbound /tmp/vbound.c && echo BOUNDS\"\"BUILT";
static const char star_line[] =
    "printf 'void q(int a[*]){}\\n' > /tmp/vstar.c; tcc -c -o /tmp/vstar.o "
    "/tmp/vstar.c > /tmp/vs.out 2>&1; echo VS\"\"RC=$?; cat /tmp/vs.out";

/*
 * A bound whose only side effect is a volatile read, (*vp + 1, 3), folds to
 * 3 but must still read *vp on entry; vp is a null pointer, so the read
 * faults and the handler prints VOLATILEREAD. GCC's program does so on both
 * targets. TinyCC took the bound for a constant and read nothing.
 */
static const char vread1_line[] =
    "printf '#include <signal.h>\\n#include <unistd.h>\\nvolatile int *vp;\\n' > /tmp/vread.c";
static const char vread2_line[] =
    "printf 'void h(int s){write(1,\"VOLAT\"\"ILEREAD\\\\n\",13);_exit(0);}\\n' >> /tmp/vread.c";
static const char vread3_line[] =
    "printf 'int f(int a[(*vp+1,3)]){return 1;}\\nint main(void){int x[3];"
    "signal(SIGSEGV,h);f(x);' >> /tmp/vread.c";
static const char vread4_line[] =
    "printf 'write(1,\"NOT\"\"READ\\\\n\",8);return 0;}\\n' >> /tmp/vread.c";
static const char vread_built_line[] =
    "tcc -static -o /tmp/vread /tmp/vread.c && echo VREAD\"\"BUILT";

/*
 * A volatile read whose value is thrown away must still be made: by the
 * bounds ((int)*vp,3), ((void)*vp,3) and (*vp,3) on entry, and by the
 * statements (void)*vp;, *vp; and (int)*vp;. vp is a null pointer, so each
 * read faults, and the handler marks its case and jumps back for the next;
 * GCC's program prints VDISCARD 111111 on both targets. TinyCC popped each
 * value without loading it and printed VDISCARD 000000.
 */
static const char vdisc1_line[] = "printf '#include <setjmp.h>\\n#include <signal.h>\\n"
                                  "#include <stdio.h>\\nvolatile int *vp;\\n' > /tmp/vdisc.c";
static const char vdisc2_line[] = "printf 'sigjmp_buf j;char r[]=\"000000\";int i;\\n"
                                  "void h(int s){r[i]=49;siglongjmp(j,1);}\\n' >> /tmp/vdisc.c";
static const char vdisc3_line[] = "printf 'int f1(int a[((int)*vp,3)]){return 0;}\\n"
                                  "int f2(int a[((void)*vp,3)]){return 0;}\\n' >> /tmp/vdisc.c";
static const char vdisc4_line[] = "printf 'int f3(int a[(*vp,3)]){return 0;}\\nvoid g1(void)"
                                  "{(void)*vp;}\\nvoid g2(void){*vp;}\\nvoid g3(void)"
                                  "{(int)*vp;}\\n' >> /tmp/vdisc.c";
static const char vdisc5_line[] = "printf 'int main(void){int x[3];signal(SIGSEGV,h);"
                                  "for(i=0;i<6;i++)if(!sigsetjmp(j,1))switch(i){\\n' >> "
                                  "/tmp/vdisc.c";
static const char vdisc6_line[] = "printf 'case 0:f1(x);break;case 1:f2(x);break;case 2:f3(x);"
                                  "break;case 3:g1();break;case 4:g2();break;default:g3();}"
                                  "\\n' >> /tmp/vdisc.c";
static const char vdisc7_line[] =
    "printf 'printf(\"VDIS\"\"CARD %%s\\\\n\",r);return 0;}\\n' >> /tmp/vdisc.c";
static const char vdisc_built_line[] =
    "tcc -static -o /tmp/vdisc /tmp/vdisc.c && echo VDISC\"\"BUILT";

/*
 * A statement expression must make the read of a statement whose value it
 * throws away before the code of the declaration after it: in
 * ({*vp;int x=(w=1);x;}), vp a null pointer, the read faults, and the
 * handler jumps out before w is stored. GCC's program prints VORDER 0 on
 * both targets. TinyCC read *vp only after the initializer had stored 1 in
 * w, and printed VORDER 1.
 */
static const char vorder1_line[] =
    "printf '#include <setjmp.h>\\n#include <signal.h>\\n#include <stdio.h>\\nvolatile int "
    "*vp;volatile int w;sigjmp_buf j;\\nvoid h(int s){siglongjmp(j,1);}\\n' > /tmp/vorder.c";
static const char vorder2_line[] =
    "printf 'int main(void){signal(SIGSEGV,h);if(!sigsetjmp(j,1))({*vp;int x=(w=1);x;});\\n' >> "
    "/tmp/vorder.c";
static const char vorder3_line[] =
    "printf 'printf(\"VOR\"\"DER %%d\\\\n\",w);return 0;}\\n' >> /tmp/vorder.c";
static const char vorder_built_line[] =
    "tcc -static -o /tmp/vorder /tmp/vorder.c && echo VORDER\"\"BUILT";

/*
 * Each volatile access must be made exactly once, and none where its operand
 * is not evaluated. vp points to a page without access: the SIGSEGV handler
 * counts the access, opens the page and sets the trap flag, so the access
 * runs again and the SIGTRAP after it closes the page. Cases c0 to c12 make
 * (void)*vp, *vp, *vp,*vp, x=(*vp,4), *vp=1, x=({*vp;}), a statement
 * expression whose read a declaration follows, x=sizeof(*vp), the skipped
 * operands of 0?*vp:1, 1?1:*vp and 0&&*vp, and the parameter bounds
 * (*vp,3) and sizeof(*vp) on entry. GCC's program at -O0 prints VCOUNT
 * 1121111000010 on both targets; TinyCC before it read a volatile value it
 * throws away printed VCOUNT 0000110000000.
 */
static const char vcount1_line[] =
    "printf '#define _GNU_SOURCE\\n#include <signal.h>\\n#include <stdio.h>\\n#include "
    "<sys/mman.h>\\nvolatile int *vp;int n,x;char *pg;\\n' > /tmp/vcount.c";
static const char vcount2_line[] =
    "printf 'void sv(int s,siginfo_t *i,void *c){ucontext_t "
    "*u=c;n++;mprotect(pg,4096,3);u->uc_mcontext.gregs[REG_EFL]|=256;}\\n' >> /tmp/vcount.c";
static const char vcount3_line[] =
    "printf 'void tr(int s,siginfo_t *i,void *c){ucontext_t "
    "*u=c;mprotect(pg,4096,0);u->uc_mcontext.gregs[REG_EFL]&=~256;}\\n' >> /tmp/vcount.c";
static const char vcount4_line[] =
    "printf 'void c0(void){(void)*vp;}void c1(void){*vp;}void c2(void){*vp,*vp;}void "
    "c3(void){x=(*vp,4);}\\n' >> /tmp/vcount.c";
static const char vcount5_line[] =
    "printf 'void c4(void){*vp=1;}void c5(void){x=({*vp;});}void c6(void){({*vp;int y=2;y;});}void "
    "c7(void){x=sizeof(*vp);}\\n' >> /tmp/vcount.c";
static const char vcount6_line[] = "printf 'void c8(void){x=0?*vp:1;}void c9(void){x=1?1:*vp;}void "
                                   "c10(void){x=0&&*vp;}\\n' >> /tmp/vcount.c";
static const char vcount7_line[] = "printf 'int f11(int a[(*vp,3)]){return 0;}int f12(int "
                                   "a[sizeof(*vp)]){return 0;}\\n' >> /tmp/vcount.c";
static const char vcount8_line[] =
    "printf 'void c11(void){int y[3];f11(y);}void c12(void){int y[4];f12(y);}\\n' >> /tmp/vcount.c";
static const char vcount9_line[] =
    "printf 'void (*c[])(void)={c0,c1,c2,c3,c4,c5,c6,c7,c8,c9,c10,c11,c12};\\nint "
    "main(void){struct sigaction a={0};int i;\\n' >> /tmp/vcount.c";
static const char vcount10_line[] =
    "printf 'pg=mmap(0,4096,0,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);vp=(int "
    "*)pg;a.sa_flags=SA_SIGINFO;\\n' >> /tmp/vcount.c";
static const char vcount11_line[] = "printf "
                                    "'a.sa_sigaction=sv;sigaction(SIGSEGV,&a,0);a.sa_sigaction=tr;"
                                    "sigaction(SIGTRAP,&a,0);\\n' >> /tmp/vcount.c";
static const char vcount12_line[] = "printf 'printf(\"VCO\"\"UNT "
                                    "\");for(i=0;i<13;i++){n=0;c[i]();printf(\"%%d\",n);}printf("
                                    "\"\\\\n\");return 0;}\\n' >> /tmp/vcount.c";
static const char vcount_built_line[] =
    "tcc -static -o /tmp/vcount /tmp/vcount.c && echo VCOUNT\"\"BUILT";

/*
 * A static program calling an IFUNC that TinyCC's assembler defines: pick is
 * a resolver that returns triple, so a call, a pointer taken at run time and
 * one in initialized data each reach triple, and the two pointers are equal.
 * GCC's program prints IFUNCCALL 21 15 6 1. TinyCC 0.9.27 ignored the type
 * and called the resolver, which returned triple's address.
 */
static const char ifunc1_line[] = "printf '#include <stdio.h>\\nint triple(int x){return x*3;}\\n"
                                  "#ifdef __x86_64__\\n' > /tmp/ifunc.c";
static const char ifunc2_line[] =
    "printf '__asm__(\".text\\\\n.globl pick\\\\n.type pick,@gnu_indirect_function\\\\n"
    "pick:\\\\nleaq triple(%%rip),%%rax\\\\nret\\\\n\");\\n#else\\n' >> /tmp/ifunc.c";
static const char ifunc3_line[] =
    "printf '__asm__(\".text\\\\n.globl pick\\\\n.type pick,@gnu_indirect_function\\\\n"
    "pick:\\\\nmovl $triple,%%eax\\\\nret\\\\n\");\\n#endif\\n' >> /tmp/ifunc.c";
static const char ifunc4_line[] = "printf 'extern int pick(int);int (*fp)(int)=pick;\\n"
                                  "int main(void){int (*p)(int)=pick;' >> /tmp/ifunc.c";
static const char ifunc5_line[] =
    "printf 'printf(\"IFUNC\"\"CALL %%d %%d %%d %%d\\\\n\",pick(7),p(5),fp(2),p==fp);"
    "return 0;}\\n' >> /tmp/ifunc.c";
static const char ifunc_built_line[] =
    "tcc -static -o /tmp/ifunc /tmp/ifunc.c && echo IFUNC\"\"BUILT";

/*
 * Arguments whose value is a jump until something loads it. f and g take a
 * structure of more than 16 bytes and a long double, which an x86-64 call
 * copies to the stack, before an argument `x && y`; TinyCC 0.9.27 skipped
 * the copy when x was false. The second printf compares numbers of 64 bits,
 * and the i386 compiler lost its second value on the path that the next
 * comparison jumped. GCC's program prints JUMPARG 170 171 171 50 1 1 1 2.
 */
static const char jump1_line[] =
    "printf '#include <stdio.h>\\nstruct s{long w[4];};\\nint f(int k,struct s a,int b){"
    "return k*100+(int)(a.w[0]+a.w[3])*10+b;}\\nint g(long double x,int b){"
    "return (int)x*10+b;}\\n' > /tmp/jump.c";
static const char jump2_line[] =
    "printf 'int main(int c,char **v){struct s a={{3,0,0,4}};int z=c-1;"
    "long long l=(long long)c<<32,m=l+6;\\n' >> /tmp/jump.c";
static const char jump3_line[] =
    "printf 'printf(\"JUMP\"\"ARG %%d %%d %%d %%d \",f(1,a,z&&c),f(1,a,z||c),"
    "f(1,a,!(z&&c)),g(5.0L,z&&c));\\n' >> /tmp/jump.c";
static const char jump4_line[] = "printf 'printf(\"%%d %%d %%d %%d\\\\n\",l<m,c&&l<m,(l==m)||l!=m,"
                                 "(char)(l+c)+(z!=c));return 0;}\\n' >> /tmp/jump.c";
static const char jump_built_line[] = "tcc -static -o /tmp/jump /tmp/jump.c && echo JUMP\"\"BUILT";
/* The compile whose file is cut at 4 KiB, the write past them failing with
 * EFBIG since the signal is ignored, and one to a device always full. */
static const char cut_line[] =
    "(trap '' XFSZ; ulimit -f 8; tcc -static -o /tmp/cut /tmp/hello.c > /tmp/cut.out 2>&1; "
    "echo CUT\"\"RC=$?); cat /tmp/cut.out; [ ! -e /tmp/cut ] && echo CUT\"\"GONE";
static const char full_line[] = "tcc -c -o /dev/full /tmp/hello.c > /tmp/full.out 2>&1; "
                                "echo FULL\"\"RC=$?; cat /tmp/full.out";

/**
 * Report a refusal of the compiler, which the last line asked for: assertion
 * `id` that the status `status` was reported, and `reason_id` that the
 * compiler said `reason`, since a refusal for the wrong reason tells the
 * student something false about the machine.
 */
static void refused(struct shell *s, const char *id, const char *status, const char *reason_id,
                    const char *reason, const char *what)
{
    char why[160];

    snprintf(why, sizeof(why), "%s was not refused", what);
    has(s, id, status, why);
    snprintf(why, sizeof(why), "%s was refused without saying why", what);
    has(s, reason_id, reason, why);
}

/**
 * Run the programs of step `vla-bounds` that read volatile objects: a bound
 * that reads one on entry, bounds and statements that throw such a read
 * away, a statement expression that must make one before the declaration
 * after it, and a count of each access, each against GCC's result.
 */
static void volatile_reads(struct shell *s)
{
    type(s, vread1_line);
    type(s, vread2_line);
    type(s, vread3_line);
    type(s, vread4_line);
    type(s, "cat /tmp/vread.c");
    type(s, vread_built_line);
    has(s, "volatile-built", "VREADBUILT",
        "the compiler did not build a program whose array parameter's bound reads a volatile "
        "object");
    type(s, "/tmp/vread");
    has(s, "volatile-read", "VOLATILEREAD",
        "an array parameter's bound did not read its volatile object on entry");
    type(s, vdisc1_line);
    type(s, vdisc2_line);
    type(s, vdisc3_line);
    type(s, vdisc4_line);
    type(s, vdisc5_line);
    type(s, vdisc6_line);
    type(s, vdisc7_line);
    type(s, "cat /tmp/vdisc.c");
    type(s, vdisc_built_line);
    has(s, "discard-built", "VDISCBUILT",
        "the compiler did not build a program that throws away volatile reads");
    type(s, "/tmp/vdisc");
    has(s, "volatile-discard", "VDISCARD 111111",
        "a volatile read whose value is thrown away was not made");
    type(s, vorder1_line);
    type(s, vorder2_line);
    type(s, vorder3_line);
    type(s, "cat /tmp/vorder.c");
    type(s, vorder_built_line);
    has(s, "order-built", "VORDERBUILT",
        "the compiler did not build a program whose statement expression reads a volatile "
        "object before a declaration");
    type(s, "/tmp/vorder");
    has(s, "volatile-order", "VORDER 0",
        "a statement expression's discarded volatile read came after the next declaration's "
        "store");
    type(s, vcount1_line);
    type(s, vcount2_line);
    type(s, vcount3_line);
    type(s, vcount4_line);
    type(s, vcount5_line);
    type(s, vcount6_line);
    type(s, vcount7_line);
    type(s, vcount8_line);
    type(s, vcount9_line);
    type(s, vcount10_line);
    type(s, vcount11_line);
    type(s, vcount12_line);
    type(s, "cat /tmp/vcount.c");
    type(s, vcount_built_line);
    has(s, "count-built", "VCOUNTBUILT",
        "the compiler did not build a program that counts its volatile accesses");
    type(s, "/tmp/vcount");
    has(s, "volatile-count", "VCOUNT 1121111000010",
        "a volatile object was not accessed exactly as often as GCC accesses it");
}

/**
 * Run the steps of case `compile` that compile array parameters of variable
 * length, an IFUNC and arguments that are pending jumps, each against GCC's
 * result for the same program.
 */
static void language(struct shell *s)
{
    net_step(&s->u, "vla-param");
    type(s, vla1_line);
    type(s, vla2_line);
    type(s, vla3_line);
    type(s, vla4_line);
    type(s, vla5_line);
    type(s, vla6_line);
    type(s, "cat /tmp/vparm.c");
    type(s, vla_built_line);
    has(s, "vla-built", "VLABUILT",
        "the compiler did not build a program whose array parameters are sized by earlier "
        "parameters");
    type(s, "/tmp/vparm");
    has(s, "vla-param", "VLAPARAM 46 3612 40",
        "an array parameter sized by an earlier parameter did not give GCC's result");

    net_step(&s->u, "vla-bounds");
    type(s, bound1_line);
    type(s, bound2_line);
    type(s, bound3_line);
    type(s, bound4_line);
    type(s, bound5_line);
    type(s, "cat /tmp/vbound.c");
    type(s, bound_built_line);
    has(s, "bounds-built", "BOUNDSBUILT",
        "the compiler did not build a program whose array parameters have bounds with side "
        "effects, earlier bindings, inner constants and an old-style declaration list");
    type(s, "/tmp/vbound");
    has(s, "vla-bounds", "VLABOUNDS 6 1207 48 9 1205",
        "an array parameter's bound did not give GCC's result");
    volatile_reads(s);
    type(s, star_line);
    refused(s, "star-refused", "VSRC=1", "star-reason", "'[*]' not allowed",
            "a [*] in a function definition");

    net_step(&s->u, "ifunc");
    type(s, ifunc1_line);
    type(s, ifunc2_line);
    type(s, ifunc3_line);
    type(s, ifunc4_line);
    type(s, ifunc5_line);
    type(s, "cat /tmp/ifunc.c");
    type(s, ifunc_built_line);
    has(s, "ifunc-built", "IFUNCBUILT", "the compiler did not build a program with an IFUNC");
    type(s, "/tmp/ifunc");
    has(s, "ifunc-call", "IFUNCCALL 21 15 6 1",
        "a call to an IFUNC did not reach the function its resolver returns");

    net_step(&s->u, "jumps");
    type(s, jump1_line);
    type(s, jump2_line);
    type(s, jump3_line);
    type(s, jump4_line);
    type(s, "cat /tmp/jump.c");
    type(s, jump_built_line);
    has(s, "jump-built", "JUMPBUILT",
        "the compiler did not build a program whose arguments are pending jumps");
    type(s, "/tmp/jump");
    has(s, "jump-arguments", "JUMPARG 170 171 171 50 1 1 1 2",
        "a call whose arguments are pending jumps did not give GCC's result");
}

/** Run step `full`: a program that cannot be written whole, at a limit of the
 * file's size and on a full device, is an error with its reason, and leaves no
 * file. */
static void cut_short(struct shell *s)
{
    net_step(&s->u, "full");
    type(s, cut_line);
    refused(s, "cut-refused", "CUTRC=1", "cut-reason", "could not write '/tmp/cut': File too large",
            "a program cut short at the limit of a file's size");
    has(s, "cut-removed", "CUTGONE", "the compiler left the program it could not write whole");
    type(s, full_line);
    refused(s, "full-refused", "FULLRC=1", "full-reason",
            "could not write '/dev/full': No space left on device", "an object on a full device");
}

/**
 * Run case `compile`, as the test account and not as root, since a compiler
 * on the machine must work for an ordinary user: the sysroot must be
 * readable by one, and the program written where one may write.
 *
 * A refused compile must leave no output, which the guest checks. Compiling
 * to an object is not refused: it makes no program to run, and it is how a
 * multi-step build works.
 *
 * The cat the machine builds from /src/utils is judged by what it does, not
 * by its bytes: the shipped one was linked against libgcc on the host and
 * this one against libtcc1.a on the machine. The reference is BusyBox's cat,
 * since this image has no /bin/cat. The input is 21 KB of a binary file, and
 * the second comparison passes two files: a cat that returned after its
 * first 4096-byte read, or stopped after its first argument, would differ.
 * The commands are chained with `&&`, so a cat that failed cannot pass by
 * leaving an old output in place. ping is the one in-house program with a
 * second source, and is linked across both and not run, since the boot has
 * no network.
 *
 * A missing system call says nothing on its own: the kernel answers -ENOSYS
 * in a register. The boot's `rach2.trace=enosys` makes the kernel print a
 * line for each missing number, once for each process, naming the process,
 * so the question is asked of the lines that name tcc, since another
 * program may ask for a call this kernel lacks and does not need. It is
 * asked last, of the whole console of the boot that has ended, so that it
 * sees what every compile asked for.
 */
static void compile(struct shell *s)
{
    char line[200];
    const char *arch, *widened;
    const char *missing;
    char *text;

    arch = getenv("ARCH");
    if (arch != NULL && strcmp(arch, "x86_64") == 0)
        widened = "WIDENED 1 1 1 12 2147483648";
    else if (arch != NULL && strcmp(arch, "i686") == 0)
        widened = "WIDENED 1 1 1 12 0";
    else {
        net_fail(&s->u, "ARCH names no architecture of the build");
        widened = "WIDENED";
    }

    net_step(&s->u, "boot");
    login(s, 1, "login");

    net_step(&s->u, "compile");
    type(s, hello_line);
    type(s, "cat /tmp/hello.c");
    type(s, built_line);
    has(s, "built", "BUILTIT", "the compiler did not build a program on the machine");
    type(s, "/tmp/hello");
    has(s, "ran", "COMPILEDHERE",
        "the program the machine compiled did not run, or printed the wrong thing");

    net_step(&s->u, "refuse");
    type(s, run_line);
    refused(s, "run-refused", "RUNRC=1", "run-reason", "cannot reach the C library", "-run");
    type(s, shared_line);
    refused(s, "shared-refused", "SHRC=1", "shared-reason", "shared is not available", "-shared");
    type(s, dynamic_line);
    refused(s, "dynamic-refused", "DYRC=1", "dynamic-reason", "must be linked with -static",
            "a link without -static");
    type(s, raw_line);
    refused(s, "raw-refused", "RWRC=1", "raw-reason", "must be an ELF", "a raw-image link");
    type(s, leftover_line);
    has(s, "no-leftovers", "NOLEFTOVERS", "a refused compile left its output behind");

    net_step(&s->u, "object");
    type(s, object_line);
    has(s, "object", "OBJECTOK", "compiling to an object was refused, and it must not be");

    net_step(&s->u, "tool");
    type(s, tool_line);
    has(s, "tool-built", "TOOLBUILT", "the machine could not compile this project's own cat");
    type(s, input_line);
    has(s, "input-made", "INPUTMADE", "the multi-block input for the comparison was not made");
    type(s, same_line);
    has(s, "same-bytes", "SAMEBYTES",
        "the cat the machine compiled does not agree with the shipped one");
    type(s, both_line);
    has(s, "both-files", "BOTHFILES", "the cat the machine compiled does not agree over two files");

    net_step(&s->u, "units");
    type(s, units_line);
    has(s, "two-units", "TWOUNITS",
        "the machine could not compile a program from two sources at once");

    net_step(&s->u, "widen");
    type(s, wide1_line);
    type(s, wide2_line);
    type(s, wide3_line);
    type(s, wide4_line);
    type(s, wide5_line);
    type(s, wide6_line);
    type(s, "cat /tmp/wide.c");
    type(s, wide_built_line);
    has(s, "widen-built", "WIDEBUILT", "the compiler did not build the program of the widening");
    type(s, "/tmp/wide");
    has(s, "widened", widened,
        "the compiler read the high half of a 64-bit register for an unsigned int it converted "
        "to floating point, or scaled an index into a variable-length array by a size held in an "
        "int");

    language(s);
    cut_short(s);

    net_step(&s->u, "end");
    finish(s, "finished");
    text = net_file(s->b.console);
    missing = net_find(text, "not implemented*(asked for by tcc)");
    net_assert(&s->u, "no-enosys", missing == NULL,
               "the compiler asked this kernel for a system call it does not have: %s",
               net_copy_line(missing, line, sizeof(line)));
    free(text);
}

/*
 * The rebuild case's project: two sources and a header they share, so that
 * touching the header must rebuild both objects and touching one source
 * exactly one. The makefile names a compiler that does not exist, and every
 * make but one overrides it on the command line: a make that ignored the
 * override would fail outright, where an override that named the built-in
 * default would prove nothing.
 *
 * make rebuilds a target whose time is not later than a prerequisite's, and
 * a fast machine can write a file and build from it within one tick of the
 * clock. So `age`, before a line that must find the tree up to date or a
 * change newer than what was built from it, gives the files times in the
 * past in the order of the build: the sources, then the objects, then the
 * program. A change made after it has the present time.
 */
static const char age_line[] = "age() { n=$(date +%s); busybox touch -c -d @$((n-4)) demo.h lib.c "
                               "main.c Makefile; busybox touch -c -d @$((n-2)) lib.o main.o; "
                               "busybox touch -c -d @$((n-1)) prog; }";
static const char lib_line[] =
    "printf '#include \"demo.h\"\\nint scale(int x){return 2*x;}\\n' > lib.c";
static const char main_line[] = "printf '#include <stdio.h>\\n#include \"demo.h\"\\nint main(void)"
                                "{printf(\"ANSWER %%d\\\\n\", scale(21));return 0;}\\n' > main.c";
static const char makefile_line[] = "printf 'CC=/no/such/compiler\\nprog: main.o lib.o\\n\\t$(CC) "
                                    "$(LDFLAGS) -o prog main.o lib.o\\nmain.o: main.c demo.h\\n"
                                    "lib.o: lib.c demo.h\\nclean:\\n\\trm -f prog main.o lib.o\\n"
                                    ".PHONY: clean\\n' > Makefile";
static const char idle1_line[] = "age; make CC=tcc > /tmp/idle1.out 2>&1; echo IDLE1\"\"RC=$? "
                                 "TCC=$(grep -c tcc /tmp/idle1.out) UP=$(grep -c 'up to date' "
                                 "/tmp/idle1.out)";
static const char change_line[] =
    "age; printf '#include \"demo.h\"\\nint scale(int x){return 3*x;}\\n' "
    "> lib.c";
static const char one_line[] = "make CC=tcc > /tmp/one.out 2>&1; echo ONE\"\"RC=$? LIB=$(grep -c "
                               "'c lib.c' /tmp/one.out) MAIN=$(grep -c 'c main.c' /tmp/one.out) "
                               "LINK=$(grep -c 'o prog' /tmp/one.out)";
static const char idle2_line[] =
    "make CC=tcc > /tmp/idle2.out 2>&1; echo IDLE2\"\"RC=$? TCC=$(grep "
    "-c tcc /tmp/idle2.out) UP=$(grep -c 'up to date' /tmp/idle2.out)";
static const char header_line[] =
    "make CC=tcc > /tmp/hdr.out 2>&1; echo HDR\"\"RC=$? LIB=$(grep -c "
    "'c lib.c' /tmp/hdr.out) MAIN=$(grep -c 'c main.c' /tmp/hdr.out)";
static const char override_line[] =
    "age; touch demo.h; make > /tmp/over.out 2>&1; echo NO\"\"OVER=$? "
    "SAW=$(grep -q 'no/such/compiler' /tmp/over.out && echo yes || "
    "echo no)";
static const char clean_line[] = "> clean; make CC=tcc clean > /tmp/clean.out 2>&1; echo "
                                 "CLEAN\"\"DONE=$? LEFT=$(ls prog main.o 2>/dev/null | wc -l)";
static const char util_line[] = "mkdir -p /tmp/u && cd /tmp/u && cp /src/utils/cat.c . && printf "
                                "'cat: cat.o\\n\\t$(CC) $(LDFLAGS) -o cat cat.o\\n' > Makefile && "
                                "make CC=tcc > /tmp/u.out 2>&1; echo UTIL\"\"RC=$?";
static const char same_util_line[] =
    "printf 'a line this machine built\\n' > /tmp/u/in.txt; /tmp/u/cat "
    "/tmp/u/in.txt > /tmp/u/mine; busybox cat /tmp/u/in.txt > "
    "/tmp/u/theirs; cmp /tmp/u/mine /tmp/u/theirs && echo "
    "UTIL\"\"SAME";
static const char stamp_line[] =
    "cd /tmp/demo && make CC=tcc > /dev/null 2>&1; age; busybox stat -c "
    "%Y lib.o > lib.o.when; busybox stat -c 'TIMES %Y %n' Makefile "
    "demo.h lib.c main.c lib.o main.o prog; echo STAMP\"\"ED=$(cat "
    "lib.o.when)";
static const char kept_line[] = "cd /tmp/demo; echo KEP\"\"T=$(busybox stat -c %Y lib.o) "
                                "WANTED=$(cat lib.o.when)";
static const char reboot_idle_line[] = "busybox stat -c 'TIMES %Y %n' Makefile demo.h lib.c main.c "
                                       "lib.o main.o prog; make CC=tcc > /tmp/r1.out 2>&1; echo "
                                       "REBOOT\"\"IDLE=$? TCC=$(grep -c tcc /tmp/r1.out); sed "
                                       "'s/^/REMADE: /' /tmp/r1.out";
static const char reboot_change_line[] = "printf '#include \"demo.h\"\\nint scale(int x){return "
                                         "4*x;}\\n' > lib.c";
static const char reboot_make_line[] = "make CC=tcc > /tmp/r2.out 2>&1; echo REBOOT\"\"RC=$? "
                                       "LIB=$(grep -c 'c lib.c' /tmp/r2.out)";

/**
 * Run case `rebuild`, as the test account, since a build tool that only root
 * can use is not the one a student needs. Every judgement is of one line's
 * own output: a count over the whole console would count the earlier lines'
 * output too.
 *
 * The first make after the build is a control: it passes on a machine with
 * no clock at all, and tells a failure below from a make that never worked.
 * After one source changes, exactly one object recompiles, the program
 * relinks once, and the program that runs is the new one, which a make that
 * rebuilt the object and never relinked would fail. The make straight after
 * that rebuild is the step that discriminates: an object that nothing
 * stamped stays older than its source, and the same rebuild runs on every
 * make. The make without the override must fail and name the compiler it
 * could not find, which gives the override on every other line its meaning.
 *
 * Then the object's time is recorded, the disk rebooted, and two things are
 * asked. The times must survive exactly, which a mount that gave every file
 * one boot-time value would fail. And the clock must not have gone back: a
 * machine whose time restarts at a boot makes a source changed after it
 * older than the object built before it, and make does nothing. The first
 * boot leaves the object's time two seconds in the past, which leaves room
 * for the part of a second the clock drops at a boot, when it starts from
 * the real-time clock's whole seconds.
 */
static void rebuild(struct shell *s)
{
    char want[80];
    long stamp, failed;

    net_step(&s->u, "boot");
    login(s, 1, "login");

    net_step(&s->u, "build");
    type(s, "cd /tmp && rm -rf demo && mkdir demo && cd demo && echo SETUP\"\"DONE");
    need(s, "SETUPDONE", "the project's directory was not made");
    type(s, age_line);
    type(s, "printf 'int scale(int);\\n' > demo.h");
    type(s, lib_line);
    type(s, main_line);
    type(s, makefile_line);
    type(s, "make CC=tcc > /tmp/first.out 2>&1; echo FIRST\"\"RC=$?");
    has(s, "first-build", "FIRSTRC=0", "make did not build the program from scratch");
    type(s, "./prog > /tmp/first.run 2>&1; echo FIRST\"\"RAN=$(cat /tmp/first.run)");
    has(s, "first-ran", "FIRSTRAN=ANSWER 42",
        "the program make built did not run, or printed the wrong thing");

    net_step(&s->u, "rebuild");
    type(s, idle1_line);
    has(s, "idle-1", "IDLE1RC=0 TCC=0 UP=1",
        "a second make with nothing changed did not report the program up to date");
    type(s, change_line);
    type(s, one_line);
    has(s, "one-source", "ONERC=0 LIB=1 MAIN=0 LINK=1",
        "changing one source did not recompile exactly it and relink once");
    type(s, "./prog > /tmp/one.run 2>&1; echo ONE\"\"RAN=$(cat /tmp/one.run)");
    has(s, "one-ran", "ONERAN=ANSWER 63", "the program did not change after its source did");
    type(s, idle2_line);
    has(s, "idle-2", "IDLE2RC=0 TCC=0 UP=1",
        "a make immediately after a rebuild ran the compiler again: nothing stamped the object");
    type(s, "age; touch demo.h");
    type(s, header_line);
    has(s, "header", "HDRRC=0 LIB=1 MAIN=1",
        "touching the shared header did not rebuild both objects");
    type(s, override_line);
    failed = number(s, "NOOVER=");
    net_assert(&s->u, "no-override", failed > 0,
               "a make whose makefile names a compiler that does not exist gave status %ld",
               failed);
    has(s, "named-compiler", "SAW=yes",
        "the make without the override did not name the compiler it could not find");
    type(s, clean_line);
    has(s, "phony-clean", "CLEANDONE=0 LEFT=0",
        ".PHONY clean did not run, or left its targets, with a file named clean present");

    net_step(&s->u, "util");
    type(s, util_line);
    has(s, "util-built", "UTILRC=0", "make could not build this project's own cat");
    type(s, same_util_line);
    has(s, "util-same", "UTILSAME", "the cat make built does not agree with the shipped one");

    net_step(&s->u, "stamp");
    type(s, stamp_line);
    stamp = number(s, "STAMPED=");
    net_assert(&s->u, "stamped", stamp > 0,
               "the object's recorded time is missing or the epoch: %ld", stamp);
    finish(s, "first-done");

    net_step(&s->u, "reboot");
    login(s, 2, "relogin");

    net_step(&s->u, "after");
    type(s, kept_line);
    snprintf(want, sizeof(want), "KEPT=%ld WANTED=%ld", stamp, stamp);
    net_assert(&s->u, "kept", stamp > 0 && s->out != NULL && strstr(s->out, want) != NULL,
               "the object's time did not survive the reboot exactly (wanted %ld)", stamp);
    type(s, reboot_idle_line);
    has(s, "reboot-idle", "REBOOTIDLE=0 TCC=0",
        "a make after a reboot rebuilt something with nothing touched");
    type(s, reboot_change_line);
    type(s, reboot_make_line);
    has(s, "reboot-change", "REBOOTRC=0 LIB=1",
        "a source changed after a reboot did not rebuild: the clock restarted");
    type(s, "./prog > /tmp/r2.run 2>&1; echo REBOOT\"\"RAN=$(cat /tmp/r2.run)");
    has(s, "reboot-ran", "REBOOTRAN=ANSWER 84",
        "the program rebuilt after the reboot is not the new one");
    finish(s, "second-done");
}

int etude_scenario(struct etude_case *c)
{
    const char *id = etude_case_id(c);
    struct shell s;

    memset(&s, 0, sizeof(s));
    net_case(&s.u, c);
    net_secret(&s.u, "test-password", s.password, sizeof(s.password));
    if (strcmp(id, "machine.tcc.compile") == 0)
        compile(&s);
    else if (strcmp(id, "machine.make.rebuild") == 0)
        rebuild(&s);
    else
        return 1;
    free(s.out);
    return net_end(&s.u);
}
