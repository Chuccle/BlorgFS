//
// The driver-wide `global`, for targets that do not compile Driver.c, which
// defines it. It is the driver's own struct, not a stand-in, so a field
// added to it appears here too. DispatchSandbox links the real Driver.c and
// must not also link this.
//
// Nor do they compile Read.c, so no read of theirs is ever on the link.
//

#include "..\..\src\Driver.h"

struct GLOBAL global;

ULONG BlorgReadFetchesInFlight(VOID)
{
    return 0;
}
