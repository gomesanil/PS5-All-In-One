#ifndef VERSION_H
#define VERSION_H

#define PSDM_NAME    "PS5 Download Manager"
/* Test builds pass their own label and number (make -f ps5.mk VERSION=... BUILD_NUM=...) */
#ifndef PSDM_VERSION
#define PSDM_VERSION "0.0.0"
#endif
#ifndef PSDM_BUILD
#define PSDM_BUILD   1
#endif

#endif /* VERSION_H */
