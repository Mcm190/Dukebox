# Turns glslang's word list into a header:  cmake -DIN=x.inc -DOUT=x.h -DNAME=x -P spirv.cmake
file(READ ${IN} words)
file(WRITE ${OUT} "#pragma once\n#include <cstdint>\nstatic const uint32_t ${NAME}[] = {\n${words}};\n")
