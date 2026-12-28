# The renderer of the games that Steam runs with Rach2's Proton: Direct3D 8 to
# 11 on OpenGL, since DXVK needs Vulkan 1.3, which a Haswell's GPU has not. A
# variable of a game's launch options goes before the one here.
user_settings = {
    "PROTON_USE_WINED3D": "1",
    "WINE_D3D_CONFIG": "renderer=gl",
}
