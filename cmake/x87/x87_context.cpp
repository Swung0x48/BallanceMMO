// VxMath's x87 control word is the physics engine's control (VXMATH_HOST_FPU_CONTROL_WORD): the precision that the first
// hull raises, a level load may reset and a snapshot stores is kept in one place, on every platform.
#include <VxFPUControlWord.h>
#include <ivu_x87.hxx>

XWORD VxGetFPUControlWord()
{
    const IVP_X87_Control control = IVP_X87_Control::current();
    const unsigned precision = control.precision == IVP_X87_Arithmetic::PRECISION_24 ? 0x0000
        : control.precision == IVP_X87_Arithmetic::PRECISION_53 ? 0x0200 : 0x0300;
    return static_cast<XWORD>(0x003F | precision | control.rounding << 10);   // 0x003F: no exception is raised
}

void VxSetFPUControlWord(XWORD word)
{
    const unsigned precision = word & 0x0300;
    IVP_X87_Control::set({precision == 0x0000 ? IVP_X87_Arithmetic::PRECISION_24
                              : precision == 0x0200 ? IVP_X87_Arithmetic::PRECISION_53 : IVP_X87_Arithmetic::PRECISION_64,
        static_cast<IVP_X87_Arithmetic::Rounding>(word >> 10 & 3)});
}

void VxSetBaseFPUControlWord() { VxSetFPUControlWord(0x003F); }   // 24 bits, to nearest
