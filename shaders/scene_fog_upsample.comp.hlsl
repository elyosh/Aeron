/* The fog volume's last pass (fog.c): the integrated volume at twice its
 * resolution across the view, from a quadratic B-spline of its columns.
 * The meshes, the sky and the effects blend linearly between the finer
 * columns, which looks close to the B-spline itself. Blending linearly
 * between the integrated columns showed them as squares wherever the light
 * changes sharply from one column to the next, such as at the base of a
 * spot light's cone.
 *
 * Each thread reads a cell's 3 x 3 neighbourhood and writes the 2 x 2 finer
 * cells over it. Their centres are a quarter of a cell from the cell's
 * centre, so the B-spline's weights are the same for every cell. */

cbuffer FogVolumeUpsample : register(b0, space2)
{
    /* xyz: the integrated volume's cells across, down and in depth. */
    uint4 size;
};

Texture3D<float4>   g_volume : register(t0, space0);
RWTexture3D<float4> g_fine   : register(u0, space1);

/* The weights of the cells before, at and after the centre, for a finer
 * cell a quarter of a cell before the centre. The one after uses them
 * reversed. */
static const float3 kQuarterBefore = float3(0.28125f, 0.6875f, 0.03125f);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= size.xy) || id.z >= size.z)
        return;
    int2   last = (int2)size.xy - 1;
    float4 cells[3][3];
    [unroll] for (int j = 0; j < 3; j++) {
        [unroll] for (int i = 0; i < 3; i++)
            cells[j][i] = g_volume.Load(int4(clamp((int2)id.xy + int2(i - 1, j - 1), 0, last), id.z, 0));
    }
    [unroll] for (int b = 0; b < 2; b++) {
        float3 wy = b == 0 ? kQuarterBefore : kQuarterBefore.zyx;
        [unroll] for (int a = 0; a < 2; a++) {
            float3 wx  = a == 0 ? kQuarterBefore : kQuarterBefore.zyx;
            float4 sum = 0.0f.xxxx;
            [unroll] for (int j = 0; j < 3; j++) {
                [unroll] for (int i = 0; i < 3; i++)
                    sum += cells[j][i] * (wx[i] * wy[j]);
            }
            g_fine[uint3(id.xy * 2u + uint2(a, b), id.z)] = sum;
        }
    }
}
