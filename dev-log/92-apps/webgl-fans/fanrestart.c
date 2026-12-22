/*
 * fanrestart.c: draw es3fPrimitiveRestartTests.js's triangle fans with a
 * restart index on the host's GL, no guest in between, after filling Mesa's
 * stream uploader with index values chosen here, and compare the picture
 * with the same fans drawn one by one, as the page does.
 *
 *   fanrestart ROUNDS
 *
 * `primed marker` leaves the indices of one large triangle, the marker, in
 * the uploader's buffers; `primed zeros` leaves zeros, whose triangles are
 * degenerate; `not primed` draws at once. A row counts the rounds whose
 * picture differs, and those that differ only inside the marker.
 */
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned int GLenum, GLuint, GLbitfield;
typedef int GLint, GLsizei;
typedef void *EGLDisplay, *EGLContext, *EGLConfig, *EGLSurface;

#define SIZE          256
#define PRIME         1000 /* a draw small enough to reach the end of each buffer */
#define FILL          (12 << 20)
#define GLFN(R, N, A) static R(*N) A

GLFN(void, glClear, (GLbitfield));
GLFN(void, glClearColor, (float, float, float, float));
GLFN(void, glViewport, (GLint, GLint, GLsizei, GLsizei));
GLFN(void, glEnable, (GLenum));
GLFN(void, glFinish, (void));
GLFN(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *));
GLFN(void, glDrawElements, (GLenum, GLsizei, GLenum, const void *));
GLFN(const char *, glGetString, (GLenum));
GLFN(GLenum, glGetError, (void));
GLFN(void, glGenBuffers, (GLsizei, GLuint *));
GLFN(void, glBindBuffer, (GLenum, GLuint));
GLFN(void, glBufferData, (GLenum, long, const void *, GLenum));
GLFN(void, glGenVertexArrays, (GLsizei, GLuint *));
GLFN(void, glBindVertexArray, (GLuint));
GLFN(void, glEnableVertexAttribArray, (GLuint));
GLFN(void, glVertexAttribPointer, (GLuint, GLint, GLenum, unsigned char, GLsizei, const void *));
GLFN(GLuint, glCreateShader, (GLenum));
GLFN(void, glShaderSource, (GLuint, GLsizei, const char *const *, const GLint *));
GLFN(void, glCompileShader, (GLuint));
GLFN(GLuint, glCreateProgram, (void));
GLFN(void, glAttachShader, (GLuint, GLuint));
GLFN(void, glLinkProgram, (GLuint));
GLFN(void, glUseProgram, (GLuint));
GLFN(void, glGenFramebuffers, (GLsizei, GLuint *));
GLFN(void, glBindFramebuffer, (GLenum, GLuint));
GLFN(void, glGenRenderbuffers, (GLsizei, GLuint *));
GLFN(void, glBindRenderbuffer, (GLenum, GLuint));
GLFN(void, glRenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei));
GLFN(void, glFramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint));

static void *(*getproc)(const char *);

static void *gl(const char *name)
{
    void *p = getproc(name);

    if (p == NULL) {
        fprintf(stderr, "fanrestart: no %s\n", name);
        exit(1);
    }
    return p;
}

static void context(void)
{
    static const int ca[] = {0x3033, 0, 0x3040, 0x40, 0x3038}; /* surface none, ES3 */
    static const int xa[] = {0x3098, 3, 0x3038};
    void *h = dlopen("libEGL.so.1", RTLD_NOW);
    EGLDisplay (*disp)(GLenum, void *, const long *);
    EGLConfig cfg;
    EGLContext cx;
    EGLDisplay d;
    int n = 0;

    if (h == NULL) {
        fprintf(stderr, "fanrestart: %s\n", dlerror());
        exit(1);
    }
    getproc = (void *(*)(const char *))dlsym(h, "eglGetProcAddress");
    disp = (EGLDisplay (*)(GLenum, void *, const long *))getproc("eglGetPlatformDisplay");
    d = disp(0x31DD, NULL, NULL); /* EGL_PLATFORM_SURFACELESS_MESA */
    if (!((int (*)(EGLDisplay, int *, int *))dlsym(h, "eglInitialize"))(d, NULL, NULL) ||
        !((int (*)(EGLDisplay, const int *, EGLConfig *, int, int *))dlsym(h, "eglChooseConfig"))(
            d, ca, &cfg, 1, &n) ||
        n == 0) {
        fprintf(stderr, "fanrestart: no display or config\n");
        exit(1);
    }
    ((int (*)(GLenum))dlsym(h, "eglBindAPI"))(0x30A0);
    cx = ((EGLContext (*)(EGLDisplay, EGLConfig, EGLContext, const int *))dlsym(
        h, "eglCreateContext"))(d, cfg, NULL, xa);
    if (!((int (*)(EGLDisplay, EGLSurface, EGLSurface, EGLContext))dlsym(h, "eglMakeCurrent"))(
            d, NULL, NULL, cx)) {
        fprintf(stderr, "fanrestart: no context\n");
        exit(1);
    }
}

static float pos[2 * 256];
static unsigned nvert, marker;
static unsigned fan[512], nfan;  /* the indices, ~0 a restart */
static int first[16], count[16]; /* each fan in them */
static const GLenum types[3] = {0x1401, 0x1403, 0x1405};
static const char *const names[3] = {"byte", "short", "int"};

static void shape(void)
{
    int f, i;

    for (f = 0; f < 16; f++) {
        float cx = -1 + 2 * (f % 4 + 0.5f) / 4, cy = -1 + 2 * (f / 4 + 0.5f) / 4;

        first[f] = (int)nfan;
        for (i = -1; i < f; i++) {
            pos[2 * nvert] = i < 0 ? cx : cx + 0.9f * cosf(i * 2 * (float)M_PI / f) / 4;
            pos[2 * nvert + 1] = i < 0 ? cy : cy + 0.9f * sinf(i * 2 * (float)M_PI / f) / 4;
            fan[nfan++] = nvert++;
        }
        count[f] = f + 1;
        if (f < 15)
            fan[nfan++] = ~0u;
    }
    /* The marker covers the picture's lower left half. */
    marker = nvert;
    pos[2 * nvert] = -1, pos[2 * nvert++ + 1] = -1;
    pos[2 * nvert] = 1, pos[2 * nvert++ + 1] = -1;
    pos[2 * nvert] = -1, pos[2 * nvert++ + 1] = 1;
}

static void put(void *to, int type, const unsigned *v, unsigned n)
{
    unsigned i;

    for (i = 0; i < n; i++)
        if (type == 0)
            ((unsigned char *)to)[i] = (unsigned char)v[i];
        else if (type == 1)
            ((unsigned short *)to)[i] = (unsigned short)v[i];
        else
            ((unsigned *)to)[i] = v[i];
}

/* Fill the uploader's buffers, to their ends and several times over, with the
 * converted indices of fans of one triangle. */
static void prime(GLuint ibo, int type, int zeros)
{
    static unsigned v[PRIME], w[PRIME];
    int i;

    for (i = 0; i < PRIME; i++)
        v[i] = zeros ? 0 : i == 0 ? marker : marker + 1 + (unsigned)(i & 1);
    put(w, type, v, PRIME);
    glBindBuffer(0x8893, ibo);
    glBufferData(0x8893, (long)PRIME << type, w, 0x88E4);
    for (i = 0; i < FILL / (3 * PRIME * (type == 2 ? 4 : 2)); i++) {
        glDrawElements(6, PRIME, types[type], NULL);
        if (i % 200 == 199)
            glFinish();
    }
    glFinish();
}

static void read_back(unsigned char *p)
{
    glFinish();
    glReadPixels(0, 0, SIZE, SIZE, 0x1908, 0x1401, p);
}

int main(int argc, char **argv)
{
    static const char *const vs = "#version 300 es\nin highp vec4 p;\n"
                                  "void main() { gl_Position = p; }\n";
    static const char *const fs = "#version 300 es\nout mediump vec4 c;\n"
                                  "void main() { c = vec4(1.0); }\n";
    static unsigned char a[SIZE * SIZE * 4], b[SIZE * SIZE * 4];
    int rounds = argc > 1 ? atoi(argv[1]) : 10, how, type, ptype, r, f, i;
    GLuint vao, bo[3], fb, rb, prog, sh;
    unsigned w[512];

    setvbuf(stdout, NULL, _IOLBF, 0);
    context();
#define LOAD(N) *(void **)&N = gl(#N)
    LOAD(glClear);
    LOAD(glClearColor);
    LOAD(glViewport);
    LOAD(glEnable);
    LOAD(glFinish);
    LOAD(glReadPixels);
    LOAD(glDrawElements);
    LOAD(glGetString);
    LOAD(glGetError);
    LOAD(glGenBuffers);
    LOAD(glBindBuffer);
    LOAD(glBufferData);
    LOAD(glGenVertexArrays);
    LOAD(glBindVertexArray);
    LOAD(glEnableVertexAttribArray);
    LOAD(glVertexAttribPointer);
    LOAD(glCreateShader);
    LOAD(glShaderSource);
    LOAD(glCompileShader);
    LOAD(glCreateProgram);
    LOAD(glAttachShader);
    LOAD(glLinkProgram);
    LOAD(glUseProgram);
    LOAD(glGenFramebuffers);
    LOAD(glBindFramebuffer);
    LOAD(glGenRenderbuffers);
    LOAD(glBindRenderbuffer);
    LOAD(glRenderbufferStorage);
    LOAD(glFramebufferRenderbuffer);
    printf("fanrestart: renderer %s; %s\n", glGetString(0x1F01), glGetString(0x1F02));

    shape();
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(3, bo);
    glBindBuffer(0x8892, bo[0]);
    glBufferData(0x8892, (long)sizeof(pos), pos, 0x88E4);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, 0x1406, 0, 0, NULL);
    prog = glCreateProgram();
    sh = glCreateShader(0x8B31), glShaderSource(sh, 1, &vs, NULL), glCompileShader(sh);
    glAttachShader(prog, sh);
    sh = glCreateShader(0x8B30), glShaderSource(sh, 1, &fs, NULL), glCompileShader(sh);
    glAttachShader(prog, sh);
    glLinkProgram(prog);
    glUseProgram(prog);
    glGenRenderbuffers(1, &rb);
    glBindRenderbuffer(0x8D41, rb);
    glRenderbufferStorage(0x8D41, 0x8058, SIZE, SIZE);
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(0x8D40, fb);
    glFramebufferRenderbuffer(0x8D40, 0x8CE0, 0x8D41, rb);
    glViewport(0, 0, SIZE, SIZE);
    glClearColor(0, 0, 0, 1);
    glEnable(0x8D69); /* PRIMITIVE_RESTART_FIXED_INDEX */

    for (how = 0; how < 3; how++)
        for (ptype = how == 0 ? 2 : 1; ptype < 3; ptype++)
            for (type = 0; type < 3; type++) {
                int wrong = 0, inside = 0, most = 0;

                for (r = 0; r < rounds; r++) {
                    int diff = 0, out = 0;

                    if (how != 0)
                        prime(bo[1], ptype, how == 2);
                    put(w, type, fan, nfan);
                    glBindBuffer(0x8893, bo[2]);
                    glBufferData(0x8893, (long)nfan << type, w, 0x88E4);
                    glClear(0x4000);
                    glDrawElements(6, (GLsizei)nfan, types[type], NULL);
                    read_back(a);
                    glClear(0x4000);
                    for (f = 0; f < 16; f++)
                        glDrawElements(6, count[f], types[type],
                                       (const void *)((size_t)first[f] << type));
                    read_back(b);
                    for (i = 0; i < SIZE * SIZE; i++)
                        if (a[4 * i] != b[4 * i]) {
                            diff++;
                            /* On or below the marker's long side, give or take a pixel. */
                            out += i % SIZE + i / SIZE > SIZE;
                        }
                    wrong += diff != 0;
                    inside += diff != 0 && out == 0;
                    most = diff > most ? diff : most;
                }
                printf("fanrestart: %s %s, fans of %s: %d of %d rounds wrong, %d only inside "
                       "the marker, at most %d pixels\n",
                       how == 0   ? "not primed"
                       : how == 1 ? "primed marker"
                                  : "primed zeros",
                       how == 0 ? "" : names[ptype], names[type], wrong, rounds, inside, most);
            }
    printf("fanrestart: gl error 0x%x\n", glGetError());
    return 0;
}
