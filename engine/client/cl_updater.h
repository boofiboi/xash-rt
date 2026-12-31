#ifndef CL_UPDATER_H
#define CL_UPDATER_H

#if XASH_RAYTRACING && XASH_WIN32 && !XASH_DEDICATED
void CL_UpdaterInit( void );
void CL_UpdaterFrame( void );
void CL_UpdaterShutdown( void );
#else
static inline void CL_UpdaterInit( void ) { }
static inline void CL_UpdaterFrame( void ) { }
static inline void CL_UpdaterShutdown( void ) { }
#endif

#endif
