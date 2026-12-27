#ifndef TAKO_CUBE_FACE_HLSLI
#define TAKO_CUBE_FACE_HLSLI

// キューブの面の番号は +X -X +Y -Y +Z -Z の順（C++ の kCubeFaceDirections、Shadow.hlsli の PointShadow と同じ）

// 面 face の uv（0〜1、左上が 0）が指す向き。面の軸の成分は ±1 になる
float3 CubeDirection(float2 uv, uint face)
{
    float2 p = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    switch (face)
    {
    case 0:  return float3(1.0, p.y, -p.x);
    case 1:  return float3(-1.0, p.y, p.x);
    case 2:  return float3(p.x, 1.0, -p.y);
    case 3:  return float3(p.x, -1.0, p.y);
    case 4:  return float3(p.x, p.y, 1.0);
    default: return float3(-p.x, p.y, -1.0);
    }
}

// CubeDirection の逆。向き（長さは問わない）が当たる面と、その uv
float2 DirectionToCube(float3 direction, out uint face)
{
    float3 size = abs(direction);
    float2 p;
    if (size.x >= size.y && size.x >= size.z)
    {
        face = direction.x >= 0.0 ? 0 : 1;
        p = float2(direction.x >= 0.0 ? -direction.z : direction.z, direction.y) / size.x;
    }
    else if (size.y >= size.z)
    {
        face = direction.y >= 0.0 ? 2 : 3;
        p = float2(direction.x, direction.y >= 0.0 ? -direction.z : direction.z) / size.y;
    }
    else
    {
        face = direction.z >= 0.0 ? 4 : 5;
        p = float2(direction.z >= 0.0 ? direction.x : -direction.x, direction.y) / size.z;
    }
    return float2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);
}

#endif
