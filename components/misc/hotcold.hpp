#ifndef OPENMW_COMPONENTS_MISC_HOTCOLD_H
#define OPENMW_COMPONENTS_MISC_HOTCOLD_H

// Marks how often a function runs.
#if defined(__GNUC__) || defined(__clang__)
#define OPENMW_HOT [[gnu::hot]]
#define OPENMW_COLD [[gnu::cold]]
#else
#define OPENMW_HOT
#define OPENMW_COLD
#endif

#endif
