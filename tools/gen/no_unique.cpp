// no_unique OBJECT: gives the symbols of an ELF file that are of the kind GNU_UNIQUE the kind GLOBAL.
//
// GCC marks the static data of templates and inline functions so, and `objcopy --keep-global-symbols` then passes over them:
// they could still be seen in libvamscore.a (tools/core_library.cmake), and a simulator in C++ had them twice. binutils 2.38 has
// no option against it that works.
#include <elf.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

int main(int argc, char** argv) {
  if (argc != 2) return 2;
  std::fstream file(argv[1], std::ios::binary | std::ios::in | std::ios::out);
  std::string bytes{std::istreambuf_iterator<char>(file), {}};
  Elf64_Ehdr header;
  if (bytes.size() >= sizeof header) std::memcpy(&header, bytes.data(), sizeof header);
  if (bytes.size() < sizeof header || std::memcmp(header.e_ident, ELFMAG, SELFMAG) != 0 ||
      header.e_ident[EI_CLASS] != ELFCLASS64) {
    std::fprintf(stderr, "no_unique: %s is no 64-bit ELF file\n", argv[1]);
    return 1;
  }
  for (size_t i = 0; i < header.e_shnum; ++i) {
    Elf64_Shdr section;
    if (header.e_shoff + (i + 1) * sizeof section > bytes.size()) return 1;
    std::memcpy(&section, bytes.data() + header.e_shoff + i * sizeof section, sizeof section);
    if (section.sh_type != SHT_SYMTAB) continue;
    if (section.sh_offset + section.sh_size > bytes.size()) return 1;
    for (size_t at = section.sh_offset; at < section.sh_offset + section.sh_size; at += sizeof(Elf64_Sym)) {
      char& info = bytes[at + offsetof(Elf64_Sym, st_info)];
      if (ELF64_ST_BIND(info) == STB_GNU_UNIQUE)
        info = static_cast<char>(ELF64_ST_INFO(STB_GLOBAL, ELF64_ST_TYPE(info)));
    }
  }
  file.clear();
  file.seekp(0).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  return file.flush() ? 0 : 1;
}
