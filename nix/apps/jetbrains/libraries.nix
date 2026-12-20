# Host libraries used by the bundled JetBrains Runtime and native tools.
p: with p; [
  stdenv.cc.cc.lib
  libglvnd
  libice
  libsm
  libxinerama
  libxxf86vm
  zlib
  # libudev.so.1, which JCEF's libcef.so, cef_server and jcef_helper link;
  # without it the IDE's embedded browser fails its health check at start.
  systemdLibs
]
