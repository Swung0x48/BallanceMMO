// The x87 control that VxMath's 2002 routines run with (VX_X87_GAME): the game thread's, which the physics engine keeps.
#include <ivu_x87.hxx>
#include <libx87/x87.h>

x87_ctx_t vx_x87_context()
{
    const IVP_X87_Control control = IVP_X87_Control::current();
    return x87_ctx_make(control.precision == IVP_X87_Arithmetic::PRECISION_24 ? X87_PREC_24
            : control.precision == IVP_X87_Arithmetic::PRECISION_53 ? X87_PREC_53 : X87_PREC_64,
        control.rounding == IVP_X87_Arithmetic::ROUND_DOWN ? X87_ROUND_DOWN
            : control.rounding == IVP_X87_Arithmetic::ROUND_UP ? X87_ROUND_UP
            : control.rounding == IVP_X87_Arithmetic::ROUND_TO_ZERO ? X87_ROUND_TO_ZERO : X87_ROUND_NEAREST);
}
