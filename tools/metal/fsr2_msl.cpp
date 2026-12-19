// Convert the FSR2 compute modules with stable HLSL resource slots.
#include <spirv_msl.hpp>
#include <fstream>
#include <iostream>
int main(int argc, char** argv) {
  if (argc != 2) return 1;
  std::ifstream input(argv[1], std::ios::binary | std::ios::ate);
  if (!input) return 1;
  std::vector<uint32_t> code(size_t(input.tellg()) / 4);
  input.seekg(0);
  input.read(reinterpret_cast<char*>(code.data()), code.size() * 4);
  spirv_cross::CompilerMSL compiler(std::move(code));
  auto options = compiler.get_msl_options();
  options.msl_version = options.make_msl_version(2, 4);
  options.enable_decoration_binding = true;
  compiler.set_msl_options(options);
  std::cout << compiler.compile();
}
