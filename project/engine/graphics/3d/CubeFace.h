#pragma once
#include <cmath>
#include <cstdint>

#include "Mat4x4Func.h"
#include "Vector3.h"

namespace Tako {

  /// <summary>
  /// キューブの 6 面の向き。番号は CubeFace.hlsli の CubeDirection と Shadow.hlsli の PointShadow と同じ並び
  /// </summary>
  inline constexpr Vector3 kCubeFaceDirections[] = {
    { 1.0f, 0.0f, 0.0f }, { -1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f }, { 0.0f, -1.0f, 0.0f }, { 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, -1.0f },
  };

  inline constexpr uint32_t kCubeFaceCount = 6;

  /// <summary>
  /// position に置いて direction（正規化済み）を向く物のワールド行列。逆行列がビュー行列になる。
  /// 面の向きを渡すと、右と上は CubeFace.hlsli の CubeDirection と同じになる
  /// </summary>
  inline Matrix4x4 MakeWorldFacing(const Vector3& position, const Vector3& direction)
  {
    // XZ 平面での向きを Y 軸まわりの角度に、上下の傾きを X 軸まわりの角度にする
    const float yaw   = std::atan2(direction.x, direction.z);
    const float pitch = std::atan2(-direction.y, std::sqrt(direction.x * direction.x + direction.z * direction.z));
    return Mat4x4::MakeAffine({ 1.0f, 1.0f, 1.0f }, Vector3{ pitch, yaw, 0.0f }, position);
  }

} // namespace Tako
