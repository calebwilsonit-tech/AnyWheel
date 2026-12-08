# cmake -DIN=file -DSYM=name -DOUT=file.cpp -P embed.cmake
file(READ ${IN} HEX HEX)
string(LENGTH "${HEX}" N)
math(EXPR LEN "${N} / 2")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," BYTES "${HEX}")
file(WRITE ${OUT} "extern const unsigned char ${SYM}[] = {${BYTES}0x00};\nextern const unsigned int ${SYM}_len = ${LEN};\n")
