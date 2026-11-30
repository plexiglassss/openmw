#ifndef LIB_CORE_TEXMAT
#define LIB_CORE_TEXMAT

// Reads the texMat0 to texMat7 parameters.
mat4 texMat(int unit)
{
    if (unit == 0)
        return texMat0;
    if (unit == 1)
        return texMat1;
    if (unit == 2)
        return texMat2;
    if (unit == 3)
        return texMat3;
    if (unit == 4)
        return texMat4;
    if (unit == 5)
        return texMat5;
    if (unit == 6)
        return texMat6;
    return texMat7;
}

#endif
