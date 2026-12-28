#pragma once

#ifdef _DEBUG

namespace Tako {

  /// <summary>
  /// 通信で送るバイト列の読み書きを assert で確かめる。Debug の起動時に 1 回呼ぶ
  /// </summary>
  TAKO_API void RunNetworkSelfTest();

} // namespace Tako

#endif // _DEBUG
