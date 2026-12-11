#include "StringUtility.h"
#include <Windows.h>

namespace Tako {
  namespace StringUtility {
    std::wstring ConvertString(const std::string& str) {
      if (str.empty()) {
        return std::wstring();
      }

      auto sizeNeeded = MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char*>(&str[0]), static_cast<int>(str.size()), NULL, 0);
      if (sizeNeeded == 0) {
        return std::wstring();
      }
      std::wstring result(sizeNeeded, 0);
      MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char*>(&str[0]), static_cast<int>(str.size()), &result[0], sizeNeeded);
      return result;
    }

    std::string ConvertString(const std::wstring& str) {
      if (str.empty()) {
        return std::string();
      }

      auto sizeNeeded = WideCharToMultiByte(CP_UTF8, 0, str.data(), static_cast<int>(str.size()), NULL, 0, NULL, NULL);
      if (sizeNeeded == 0) {
        return std::string();
      }
      std::string result(sizeNeeded, 0);
      WideCharToMultiByte(CP_UTF8, 0, str.data(), static_cast<int>(str.size()), result.data(), sizeNeeded, NULL, NULL);
      return result;
    }

    std::u32string ConvertToUtf32(const std::string& utf8) {
      const std::wstring utf16 = ConvertString(utf8);
      std::u32string     codes;
      codes.reserve(utf16.size());
      for (size_t i = 0; i < utf16.size(); ++i) {
        char32_t code = utf16[i];
        if (code >= 0xD800 && code <= 0xDBFF && i + 1 < utf16.size()) {
          code = 0x10000 + ((code - 0xD800) << 10) + (utf16[++i] - 0xDC00);
        }
        codes.push_back(code);
      }
      return codes;
    }
  }
} // namespace Tako