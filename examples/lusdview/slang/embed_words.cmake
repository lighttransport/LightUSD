# Embed a binary (SPIR-V) as a 4-byte-aligned byte array using regex passes.
# cuda/embed_binary.cmake appends one byte at a time, which is quadratic and
# takes many minutes on multi-MB SPIR-V.
if(NOT DEFINED INPUT OR NOT DEFINED OUTPUT OR NOT DEFINED SYMBOL)
  message(FATAL_ERROR "embed_words.cmake requires INPUT, OUTPUT, and SYMBOL")
endif()
file(READ "${INPUT}" _hex HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _body "${_hex}")
file(WRITE "${OUTPUT}"
    "#pragma once\n#include <cstddef>\n"
    "alignas(4) static const unsigned char ${SYMBOL}[] = {\n${_body}\n};\n"
    "static constexpr std::size_t ${SYMBOL}Size = sizeof(${SYMBOL});\n")
