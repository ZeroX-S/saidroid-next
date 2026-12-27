// Unit test for pure C++17 container-ime.hpp Maliit protocol & input-type mapping.
#include "../container-ime.hpp"
#include <cassert>
#include <iostream>

int main() {
  using namespace saildroid::cime;

  // InputType mapping: Text=1, Number=2, Phone=3, Email=1|0x20, URI=1|0x10
  assert(android_input_type_to_maliit(1) == 0);
  assert(android_input_type_to_maliit(2) == 1);
  assert(android_input_type_to_maliit(3) == 2);
  assert(android_input_type_to_maliit(1 | 0x20) == 4);
  assert(android_input_type_to_maliit(1 | 0x10) == 5);

  // Password detection
  assert(!android_input_type_is_password(1));
  assert(android_input_type_is_password(1 | 0x80));   // TEXT_VARIATION_PASSWORD
  assert(android_input_type_is_password(1 | 0x90));   // TEXT_VARIATION_VISIBLE_PASSWORD
  assert(android_input_type_is_password(1 | 0xe0));   // TEXT_VARIATION_WEB_PASSWORD
  assert(android_input_type_is_password(2 | 0x10));   // NUMBER_VARIATION_PASSWORD

  // UTF-8 safe bounding with CJK multibyte characters (3 bytes per char)
  std::string cjk = "你好世界测试";  // 18 bytes
  assert(bound_utf8(cjk, 7) == "你好");  // must not split 3rd char!
  assert(bound_utf8(cjk, 64) == cjk);

  // Event JSON serialization (valid UTF-8 + newline-delimited)
  std::string msg = encode_host_event({{"op", "commit"}, {"text", "你好Sailfish"}});
  assert(msg.back() == '\n');
  auto parsed = Json::parse(msg);
  assert(parsed.at("op") == "commit" && parsed.at("text") == "你好Sailfish");

  std::cout << "CONTAINER_IME_MALIIT=PASS|input_types=ok|password=ok|utf8_bound=ok\n";
  return 0;
}
