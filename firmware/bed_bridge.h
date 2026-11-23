#pragma once
#include <Matter.h>

namespace bedbridge {
bool begin(MatterDimmableLight (&axes)[2], MatterOnOffPlugin (&switches)[3], char (&names)[5][32]);
void reportReachable(bool fresh);
}
