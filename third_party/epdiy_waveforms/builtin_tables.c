/*
 * squid (MIT): the single translation unit that instantiates the vendored
 * epdiy_*.h tables. Those headers define (not declare) their objects, so each
 * must be compiled exactly once.
 */
#include "boards/common/display/epdiy/epd_internals.h"

#include "src/epdiy_ED047TC1.h"
#include "src/epdiy_ED047TC2.h"
#include "src/epdiy_ED060SC4.h"
#include "src/epdiy_ED060SCT.h"
#include "src/epdiy_ED060XC3.h"
#include "src/epdiy_ED097OC4.h"
#include "src/epdiy_ED097TC2.h"
#include "src/epdiy_ED133UT2.h"
#include "src/epdiy_NULL.h"
