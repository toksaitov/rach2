/* constant_table.exe ROWS...: runs a Direct3D 11 compute shader whose
 * immediate constant buffer has ROWS rows, a multiple of 4, and counts the
 * rows it does not copy as they are. A compiler may write such a table as
 * instructions, so the shader is given as its tokens. It needs
 * libvkd3d-shader-1.dll, which signs them, beside it. */
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <stdio.h>
#include <stdlib.h>

struct code {
    const void *data;
    size_t size;
};

struct section {
    unsigned int tag;
    struct code data;
};

static const unsigned int body[] = {
    0x0400009e, 0x0011e000, 0, 16,         /* dcl_uav_structured u0, 16 */
    0x0200005f, 0x00020012,                /* dcl_input vThreadID.x */
    0x02000068, 1,                         /* dcl_temps 1 */
    0x0400009b, 4, 1, 1,                   /* dcl_thread_group 4, 1, 1 */
    0x04000036, 0x00100012, 0, 0x0002000a, /* mov r0.x, vThreadID.x */
    0x090000a8, 0x0011e0f2, 0, 0x0002000a, /* store_structured u0.xyzw, */
    0x00004001, 0, 0x00909e46, 0x0010000a, 0, /* vThreadID.x, 0, icb[r0.x] */
    0x0100003e                             /* ret */
};

static float value(unsigned int row, unsigned int column)
{
    static const float add[4] = {0.0f, 0.5f, 1.25f, 1.0f};

    return column == 3 ? 1.0f : row * (column == 2 ? 2 : 1) + add[column];
}

static HRESULT make_shader(ID3D11Device *device, unsigned int rows, ID3D11ComputeShader **shader)
{
    int(__cdecl * serialize)(size_t, const struct section *, struct code *, char **);
    unsigned int *t = malloc((4 * rows + 64) * sizeof(*t)), n = 0, i;
    struct section shex;
    struct code dxbc = {0};
    float f;

    serialize = (void *)GetProcAddress(LoadLibraryA("libvkd3d-shader-1.dll"), "vkd3d_shader_serialize_dxbc");
    if (!t || !serialize)
        return E_FAIL;
    t[n++] = 0x00050050; /* cs_5_0 */
    t[n++] = 0;          /* the length, below */
    t[n++] = 0x0100086a; /* dcl_globalFlags refactoringAllowed */
    t[n++] = 0x00001835; /* dcl_immediateConstantBuffer */
    t[n++] = 2 + 4 * rows;
    for (i = 0; i < 4 * rows; i++) {
        f = value(i / 4, i % 4);
        t[n++] = *(unsigned int *)&f;
    }
    for (i = 0; i < sizeof(body) / sizeof(*body); i++)
        t[n++] = body[i];
    t[1] = n;
    shex.tag = MAKEFOURCC('S', 'H', 'E', 'X');
    shex.data.data = t;
    shex.data.size = n * sizeof(*t);
    if (serialize(1, &shex, &dxbc, NULL) < 0)
        return E_FAIL;
    return ID3D11Device_CreateComputeShader(device, dxbc.data, dxbc.size, NULL, shader);
}

static int run(ID3D11Device *device, ID3D11DeviceContext *context, unsigned int rows)
{
    D3D11_UNORDERED_ACCESS_VIEW_DESC view = {0};
    D3D11_BUFFER_DESC desc = {0};
    D3D11_MAPPED_SUBRESOURCE map;
    ID3D11UnorderedAccessView *uav;
    ID3D11ComputeShader *shader;
    ID3D11Buffer *buffer, *copy;
    unsigned int i, wrong = 0;
    HRESULT hr;

    hr = make_shader(device, rows, &shader);
    if (FAILED(hr)) {
        printf("%u rows: no shader, %#lx\n", rows, (unsigned long)hr);
        return 1;
    }
    desc.ByteWidth = 16 * rows;
    desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    desc.StructureByteStride = 16;
    ID3D11Device_CreateBuffer(device, &desc, NULL, &buffer);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    ID3D11Device_CreateBuffer(device, &desc, NULL, &copy);
    view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    view.Buffer.NumElements = rows;
    ID3D11Device_CreateUnorderedAccessView(device, (ID3D11Resource *)buffer, &view, &uav);
    ID3D11DeviceContext_CSSetShader(context, shader, NULL, 0);
    ID3D11DeviceContext_CSSetUnorderedAccessViews(context, 0, 1, &uav, NULL);
    ID3D11DeviceContext_Dispatch(context, rows / 4, 1, 1);
    ID3D11DeviceContext_CopyResource(context, (ID3D11Resource *)copy, (ID3D11Resource *)buffer);
    hr = ID3D11DeviceContext_Map(context, (ID3D11Resource *)copy, 0, D3D11_MAP_READ, 0, &map);
    if (FAILED(hr)) {
        printf("%u rows: no result, %#lx\n", rows, (unsigned long)hr);
        return 1;
    }
    for (i = 0; i < rows; i++) {
        const float *f = (const float *)map.pData + 4 * i;

        wrong += f[0] != value(i, 0) || f[1] != value(i, 1) || f[2] != value(i, 2) || f[3] != value(i, 3);
    }
    ID3D11DeviceContext_Unmap(context, (ID3D11Resource *)copy, 0);
    printf("%u rows: %u wrong\n", rows, wrong);
    return wrong != 0;
}

int main(int argc, char **argv)
{
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    ID3D11DeviceContext *context;
    ID3D11Device *device;
    int i, status = 0;

    if (FAILED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, &level, 1, D3D11_SDK_VERSION, &device, NULL,
                                 &context))) {
        puts("no Direct3D 11 device");
        return 2;
    }
    for (i = 1; i < argc; i++)
        status |= run(device, context, atoi(argv[i]));
    return status;
}
