# viewport.py: draw a square over viewports that lie between pixels, and print
# which of the 8 x 8 pixels it fills beside those whose centers they hold.
import ctypes as C
E=C.CDLL('/run/opengl-driver/lib/libEGL.so.1') if __import__('os').path.exists('/run/opengl-driver/lib/libEGL.so.1') else C.CDLL(sorted(__import__('glob').glob('/nix/store/*libglvnd-1.7.0/lib/libEGL.so.1'))[0])
V=C.c_void_p;I=C.c_int;U=C.c_uint;F=C.c_float
E.eglGetProcAddress.restype=V;E.eglCreateContext.restype=V;E.eglCreateContext.argtypes=[V]*4;E.eglMakeCurrent.argtypes=[V]*4;E.eglInitialize.argtypes=[V]*3
g=lambda n,r,*t:C.CFUNCTYPE(r,*t)(E.eglGetProcAddress(n.encode()))
d=g('eglGetPlatformDisplay',V,U,V,V)(0x31DD,None,None);E.eglInitialize(d,None,None);E.eglBindAPI(0x30A2)
c=E.eglCreateContext(d,None,None,(I*7)(0x3098,4,0x30FB,5,0x30FD,1,0x3038));E.eglMakeCurrent(d,None,None,c)
def sh(k,s):
    o=g('glCreateShader',U,U)(k);b=C.c_char_p(s);g('glShaderSource',None,U,I,V,V)(o,1,C.byref(b),None);g('glCompileShader',None,U)(o);return o
p=g('glCreateProgram',U)()
for o in (sh(0x8B31,b'#version 450\nvoid main(){gl_Position=vec4((gl_VertexID&1)*2-1,(gl_VertexID>>1)*2-1,0,1);}'),sh(0x8B30,b'#version 450\nout vec4 c;void main(){c=vec4(1,0,0,1);}')): g('glAttachShader',None,U,U)(p,o)
g('glLinkProgram',None,U)(p);g('glUseProgram',None,U)(p)
a=U();g('glGenVertexArrays',None,I,V)(1,C.byref(a));g('glBindVertexArray',None,U)(a);W,H=8,8
t=U();g('glGenTextures',None,I,V)(1,C.byref(t));g('glBindTexture',None,U,U)(0xDE1,t);g('glTexStorage2D',None,U,I,U,I,I)(0xDE1,1,0x8058,W,H)
f=U();g('glGenFramebuffers',None,I,V)(1,C.byref(f));g('glBindFramebuffer',None,U,U)(0x8D40,f);g('glFramebufferTexture2D',None,U,U,U,U,I)(0x8D40,0x8CE0,0xDE1,t,0)
bad=0;n=0
for x,y,w,h in [(0,0,8,8),(-63/128,-63/128,8,8),(63/128,63/128,4,4),(1.25,2.75,3.5,4),(0.6,0.4,5,5),(2,3,4,4),(-0.75,1.1,6.3,5.7),(3.9,3.9,2.2,2.2)]:
    g('glClearColor',None,F,F,F,F)(0,0,0,0);g('glClear',None,U)(0x4000);g('glViewportIndexedf',None,U,F,F,F,F)(0,x,y,w,h);g('glDrawArrays',None,U,I,I)(5,0,4)
    b=(C.c_ubyte*(W*H*4))();g('glReadPixels',None,I,I,I,I,U,U,V)(0,0,W,H,0x1908,0x1401,b)
    got={(i,j) for j in range(H) for i in range(W) if b[(j*W+i)*4]}
    want={(i,j) for j in range(H) for i in range(W) if x<i+.5<x+w and y<j+.5<y+h};n+=1;bad+=got!=want
    print('%-30s %s'%((x,y,w,h),'right, %d pixels'%len(got) if got==want else 'WRONG: %d pixels missing, %d too many of %d'%(len(want-got),len(got-want),len(want))))
print('%s: %d of %d wrong'%(g('glGetString',C.c_char_p,U)(0x1F01).decode(),bad,n))
