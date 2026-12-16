# Host libraries used by the bundled JetBrains Runtime and native tools.
p: with p; [
  stdenv.cc.cc.lib
  libglvnd
  libice
  libsm
  libxinerama
  libxxf86vm
  zlib
]
