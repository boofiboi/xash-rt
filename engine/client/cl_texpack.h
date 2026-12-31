#ifndef CL_TEXPACK_H
#define CL_TEXPACK_H

#if XASH_RAYTRACING && !XASH_DEDICATED && ( XASH_WIN32 || XASH_LINUX )
void CL_TexPackInit( void );
void CL_TexPackFrame( void );
void CL_TexPackShutdown( void );
#else
static inline void CL_TexPackInit( void ) { }
static inline void CL_TexPackFrame( void ) { }
static inline void CL_TexPackShutdown( void ) { }
#endif

#endif
