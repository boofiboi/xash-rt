#include "common.h"
#include "client.h"
#include "net_ws.h"
#include "cl_texpack.h"

#if XASH_RAYTRACING && !XASH_DEDICATED && ( XASH_WIN32 || XASH_LINUX )

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>

#if XASH_WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#define TP_SEP '\\'
#else
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#define TP_SEP '/'
#endif

#include "7z.h"
#include "7zAlloc.h"
#include "7zCrc.h"
#include "Lzma2Dec.h"

#define RT_TEXPACK_URL "https://drive.usercontent.google.com/download?id=1Zpvk4dalmzlVrpK_xk0g_wVvKZNFkgR-&export=download&confirm=t"
#define RT_TEXPACK_EST_BYTES ((int64_t)214939194LL)
#define RT_TEXPACK_MIN_FREE_BYTES ((uint64_t)2684354560ULL)
#define RT_TEXPACK_MARKER "resrced-v1\n"
#define RT_TEXPACK_IO_BUF_SIZE (512 * 1024)
#define RT_TEXPACK_LOOK_BUF_SIZE (64 * 1024)
#define RT_TEXPACK_METHOD_COPY 0
#define RT_TEXPACK_METHOD_LZMA2 0x21

enum
{
	RT_TEX_IDLE = 0,
	RT_TEX_CONFIRM = 1,
	RT_TEX_DOWNLOADING = 2,
	RT_TEX_EXTRACTING = 3,
	RT_TEX_RESTART_READY = 4,
	RT_TEX_ERROR = 5
};

static CVAR_DEFINE_AUTO( rt_upscaled_textures, "0", FCVAR_RENDERINFO | FCVAR_PRIVILEGED, "load upscaled textures from rt/mat_upscaled" );
static CVAR_DEFINE_AUTO( rt_texpack_installed, "0", FCVAR_READ_ONLY, "whether upscaled texture pack is installed" );
static CVAR_DEFINE_AUTO( rt_texpack_state, "0", FCVAR_READ_ONLY, "current texture pack manager state" );
static CVAR_DEFINE_AUTO( rt_texpack_progress, "0", FCVAR_READ_ONLY, "current texture pack progress" );
static CVAR_DEFINE_AUTO( rt_texpack_message, "", FCVAR_READ_ONLY, "current texture pack status message" );

typedef struct
{
	ISeekInStream vt;
	FILE *fp;
} tp_seek_stream_t;

typedef struct
{
	char out_path[MAX_SYSPATH];
	FILE *fp;
	uint64_t rem;
	uint32_t crc;
	uint32_t expected_crc;
	qboolean has_crc;
	qboolean keep;
} tp_active_file_t;

typedef struct
{
	qboolean inited;
	void *dl_handle;
	qboolean dl_pending_extract;
	qboolean extract_running;
	volatile int cancel_extract;
	volatile int extract_done;
	volatile int extract_ok;
	volatile int64_t extract_bytes_done;
	volatile int64_t extract_bytes_total;
	volatile int32_t extract_files_done;
	volatile int32_t extract_files_total;
	char extract_error[256];
	int64_t dl_last_bytes;
	double dl_last_time;
	double ex_last_time;
	char hl_root[MAX_SYSPATH];
	char exe_path[MAX_SYSPATH];
	char rt_dir[MAX_SYSPATH];
	char part_path[MAX_SYSPATH];
	char archive_path[MAX_SYSPATH];
	char tmp_dir[MAX_SYSPATH];
	char final_dir[MAX_SYSPATH];
	char marker_path[MAX_SYSPATH];
#if XASH_WIN32
	HANDLE thread;
#else
	pthread_t thread;
	qboolean thread_valid;
#endif
} tp_state_t;

static tp_state_t g_tex;

static const ISzAlloc g_tp_alloc = { SzAlloc, SzFree };

static void TP_AtomicStoreI32( volatile int *ptr, int val )
{
#if XASH_WIN32
	InterlockedExchange( (volatile LONG *)ptr, (LONG)val );
#else
	__atomic_store_n( ptr, val, __ATOMIC_RELEASE );
#endif
}

static int TP_AtomicLoadI32( volatile int *ptr )
{
#if XASH_WIN32
	return (int)InterlockedCompareExchange( (volatile LONG *)ptr, 0, 0 );
#else
	return __atomic_load_n( ptr, __ATOMIC_ACQUIRE );
#endif
}

static void TP_AtomicStoreI64( volatile int64_t *ptr, int64_t val )
{
#if XASH_WIN32
	InterlockedExchange64( (volatile LONGLONG *)ptr, (LONGLONG)val );
#else
	__atomic_store_n( ptr, val, __ATOMIC_RELEASE );
#endif
}

static int64_t TP_GetI64( volatile int64_t *ptr )
{
#if XASH_WIN32
	return (int64_t)InterlockedCompareExchange64( (volatile LONGLONG *)ptr, 0, 0 );
#else
	return __atomic_load_n( ptr, __ATOMIC_ACQUIRE );
#endif
}

static int32_t TP_GetI32( volatile int32_t *ptr )
{
	return (int32_t)TP_AtomicLoadI32( (volatile int *)ptr );
}

static void TP_SetI32( volatile int32_t *ptr, int32_t val )
{
	TP_AtomicStoreI32( (volatile int *)ptr, (int)val );
}

static qboolean TP_FileExists( const char *path )
{
#if XASH_WIN32
	DWORD attrs = GetFileAttributesA( path );
	return attrs != INVALID_FILE_ATTRIBUTES && !( attrs & FILE_ATTRIBUTE_DIRECTORY );
#else
	struct stat st;
	return stat( path, &st ) == 0 && S_ISREG( st.st_mode );
#endif
}

static void TP_DeleteFile( const char *path )
{
#if XASH_WIN32
	DeleteFileA( path );
#else
	unlink( path );
#endif
}

static qboolean TP_MkDirOne( const char *path )
{
#if XASH_WIN32
	if( CreateDirectoryA( path, NULL ))
		return true;
	return GetLastError() == ERROR_ALREADY_EXISTS;
#else
	if( mkdir( path, 0755 ) == 0 )
		return true;
	return errno == EEXIST;
#endif
}

static qboolean TP_MakeParentDirs( const char *full_path )
{
	char tmp[MAX_SYSPATH];
	char *p;

	Q_strncpy( tmp, full_path, sizeof( tmp ));

	for( p = tmp; *p; p++ )
	{
		if( *p == '/' || *p == '\\' )
		{
#if XASH_WIN32
			if( p > tmp && *( p - 1 ) == ':' )
				continue;
#else
			if( p == tmp )
				continue;
#endif
			*p = '\0';
			if( tmp[0] && !TP_MkDirOne( tmp ))
				return false;
			*p = TP_SEP;
		}
	}

	return true;
}

static void TP_RemoveDirRecursive( const char *dir )
{
#if XASH_WIN32
	char pattern[MAX_SYSPATH];
	char child[MAX_SYSPATH];
	WIN32_FIND_DATAA fd;
	HANDLE h;

	Q_snprintf( pattern, sizeof( pattern ), "%s\\*", dir );
	h = FindFirstFileA( pattern, &fd );
	if( h != INVALID_HANDLE_VALUE )
	{
		do
		{
			if( !strcmp( fd.cFileName, "." ) || !strcmp( fd.cFileName, ".." ))
				continue;
			Q_snprintf( child, sizeof( child ), "%s\\%s", dir, fd.cFileName );
			if( fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY )
				TP_RemoveDirRecursive( child );
			else
				DeleteFileA( child );
		} while( FindNextFileA( h, &fd ));
		FindClose( h );
	}
	RemoveDirectoryA( dir );
#else
	DIR *d = opendir( dir );
	if( d )
	{
		struct dirent *ent;
		char child[MAX_SYSPATH];
		while(( ent = readdir( d )) != NULL )
		{
			struct stat st;
			if( !strcmp( ent->d_name, "." ) || !strcmp( ent->d_name, ".." ))
				continue;
			Q_snprintf( child, sizeof( child ), "%s/%s", dir, ent->d_name );
			if( lstat( child, &st ) == 0 && S_ISDIR( st.st_mode ))
				TP_RemoveDirRecursive( child );
			else
				unlink( child );
		}
		closedir( d );
	}
	rmdir( dir );
#endif
}

static qboolean TP_RenamePath( const char *src, const char *dst )
{
#if XASH_WIN32
	return MoveFileExA( src, dst, MOVEFILE_REPLACE_EXISTING ) != 0;
#else
	return rename( src, dst ) == 0;
#endif
}

static qboolean TP_CheckFreeSpace( const char *dir, uint64_t required_bytes )
{
	TP_MkDirOne( dir );
#if XASH_WIN32
	ULARGE_INTEGER avail;
	if( !GetDiskFreeSpaceExA( dir, &avail, NULL, NULL ))
		return true;
	return avail.QuadPart >= required_bytes;
#else
	struct statvfs st;
	if( statvfs( dir, &st ) != 0 )
		return true;
	return (uint64_t)st.f_bavail * (uint64_t)st.f_frsize >= required_bytes;
#endif
}

static int64_t TP_FileSeek( FILE *fp, int64_t offset, int origin )
{
#if XASH_WIN32
	return _fseeki64( fp, offset, origin );
#else
	return fseeko( fp, (off_t)offset, origin );
#endif
}

static int64_t TP_FileTell( FILE *fp )
{
#if XASH_WIN32
	return _ftelli64( fp );
#else
	return (int64_t)ftello( fp );
#endif
}

static SRes TP_SeekStreamRead( ISeekInStreamPtr pp, void *buf, size_t *size )
{
	const tp_seek_stream_t *s = (const tp_seek_stream_t *)pp;
	size_t want = *size;
	size_t got;

	if( want == 0 )
		return SZ_OK;

	got = fread( buf, 1, want, s->fp );
	*size = got;

	if( got != want && ferror( s->fp ))
		return SZ_ERROR_READ;

	return SZ_OK;
}

static SRes TP_SeekStreamSeek( ISeekInStreamPtr pp, Int64 *pos, ESzSeek origin )
{
	const tp_seek_stream_t *s = (const tp_seek_stream_t *)pp;
	int whence = SEEK_SET;

	switch( origin )
	{
	case SZ_SEEK_SET: whence = SEEK_SET; break;
	case SZ_SEEK_CUR: whence = SEEK_CUR; break;
	case SZ_SEEK_END: whence = SEEK_END; break;
	default: return SZ_ERROR_PARAM;
	}

	if( TP_FileSeek( s->fp, (int64_t)( *pos ), whence ) != 0 )
		return SZ_ERROR_READ;

	*pos = (Int64)TP_FileTell( s->fp );
	return ( *pos >= 0 ) ? SZ_OK : SZ_ERROR_READ;
}

static qboolean TP_Utf16ToUtf8( const UInt16 *src, size_t src_len, char *dst, size_t dst_size )
{
	size_t i = 0;
	size_t o = 0;

	while( i < src_len && src[i] != 0 )
	{
		uint32_t cp = src[i++];
		if( cp >= 0xD800 && cp <= 0xDBFF && i < src_len && src[i] >= 0xDC00 && src[i] <= 0xDFFF )
		{
			uint32_t lo = src[i++];
			cp = 0x10000 + ((( cp - 0xD800 ) << 10 ) | ( lo - 0xDC00 ));
		}

		if( cp < 0x80 )
		{
			if( o + 1 >= dst_size ) return false;
			dst[o++] = (char)cp;
		}
		else if( cp < 0x800 )
		{
			if( o + 2 >= dst_size ) return false;
			dst[o++] = (char)( 0xC0 | ( cp >> 6 ));
			dst[o++] = (char)( 0x80 | ( cp & 0x3F ));
		}
		else if( cp < 0x10000 )
		{
			if( o + 3 >= dst_size ) return false;
			dst[o++] = (char)( 0xE0 | ( cp >> 12 ));
			dst[o++] = (char)( 0x80 | (( cp >> 6 ) & 0x3F ));
			dst[o++] = (char)( 0x80 | ( cp & 0x3F ));
		}
		else
		{
			if( o + 4 >= dst_size ) return false;
			dst[o++] = (char)( 0xF0 | ( cp >> 18 ));
			dst[o++] = (char)( 0x80 | (( cp >> 12 ) & 0x3F ));
			dst[o++] = (char)( 0x80 | (( cp >> 6 ) & 0x3F ));
			dst[o++] = (char)( 0x80 | ( cp & 0x3F ));
		}
	}

	dst[o] = '\0';
	return true;
}

static qboolean TP_IsSafeRelPath( const char *name )
{
	const char *p = name;

	if( !name || !name[0] )
		return false;

	if( name[0] == '/' || name[0] == '\\' )
		return false;

	if( strchr( name, ':' ))
		return false;

	while( *p )
	{
		if( p[0] == '.' && p[1] == '.' && ( p[2] == '/' || p[2] == '\\' || p[2] == '\0' ))
			return false;

		while( *p && *p != '/' && *p != '\\' )
			p++;

		while( *p == '/' || *p == '\\' )
			p++;
	}

	return true;
}

static qboolean TP_MapArchivePath( const char *raw_name, char *out_path, size_t out_size )
{
	char norm[MAX_SYSPATH];
	size_t i, len;
	const char *rel = NULL;

	if( !TP_IsSafeRelPath( raw_name ))
		return false;

	len = strlen( raw_name );
	if( len >= sizeof( norm ))
		return false;

	for( i = 0; i < len; i++ )
		norm[i] = ( raw_name[i] == '\\' ) ? '/' : raw_name[i];
	norm[len] = '\0';

	if( !Q_strnicmp( norm, "rt/mat/", 7 ))
	{
		rel = norm + 7;
		len = strlen( rel );
		if( len < 6 || Q_stricmp( rel + len - 5, ".ktx2" ))
			return false;
	}
	else if( !Q_stricmp( norm, "CREDITS.txt" ))
	{
		rel = "CREDITS.txt";
	}
	else
	{
		return false;
	}

	if( Q_snprintf( out_path, out_size, "%s%c%s", g_tex.tmp_dir, TP_SEP, rel ) >= (int)out_size )
		return false;

#if XASH_WIN32
	for( i = 0; out_path[i]; i++ )
	{
		if( out_path[i] == '/' )
			out_path[i] = '\\';
	}
#endif

	return true;
}

static void TP_SetExtractError( const char *msg )
{
	Q_strncpy( g_tex.extract_error, msg, sizeof( g_tex.extract_error ));
}

static void TP_CloseActiveFile( tp_active_file_t *af )
{
	if( af->fp )
	{
		fclose( af->fp );
		af->fp = NULL;
	}
	af->rem = 0;
	af->keep = false;
	af->has_crc = false;
}

static qboolean TP_FinalizeActiveFile( tp_active_file_t *af )
{
	if( af->fp )
	{
		if( fclose( af->fp ) != 0 )
		{
			af->fp = NULL;
			TP_SetExtractError( "Disk write error during extraction." );
			return false;
		}
		af->fp = NULL;
	}

	if( af->keep && af->has_crc && CRC_GET_DIGEST( af->crc ) != af->expected_crc )
	{
		TP_SetExtractError( "Archive CRC mismatch during extraction." );
		return false;
	}

	af->keep = false;
	af->has_crc = false;
	return true;
}

static qboolean TP_OpenNextFile( const CSzArEx *db, UInt32 *cur_file, UInt32 end_file, tp_active_file_t *af )
{
	while( *cur_file < end_file )
	{
		UInt32 fi = ( *cur_file )++;
		size_t name_len;
		UInt16 utf16_buf[MAX_SYSPATH];
		char utf8_name[MAX_SYSPATH];
		uint64_t fsize;

		if( SzArEx_IsDir( db, fi ))
		{
			TP_SetI32( &g_tex.extract_files_done, TP_GetI32( &g_tex.extract_files_done ) + 1 );
			continue;
		}

		name_len = SzArEx_GetFileNameUtf16( db, fi, NULL );
		if( name_len == 0 || name_len > sizeof( utf16_buf ) / sizeof( utf16_buf[0] ))
		{
			TP_SetExtractError( "Archive entry filename is too long." );
			return false;
		}

		SzArEx_GetFileNameUtf16( db, fi, utf16_buf );
		if( !TP_Utf16ToUtf8( utf16_buf, name_len, utf8_name, sizeof( utf8_name )))
		{
			TP_SetExtractError( "Invalid archive entry filename encoding." );
			return false;
		}

		if( !TP_IsSafeRelPath( utf8_name ))
		{
			TP_SetExtractError( "Refused unsafe path inside archive." );
			return false;
		}

		fsize = (uint64_t)SzArEx_GetFileSize( db, fi );
		af->fp = NULL;
		af->rem = fsize;
		af->crc = CRC_INIT_VAL;
		af->has_crc = SzBitWithVals_Check( &db->CRCs, fi ) ? true : false;
		af->expected_crc = af->has_crc ? db->CRCs.Vals[fi] : 0;
		af->keep = TP_MapArchivePath( utf8_name, af->out_path, sizeof( af->out_path ));

		if( af->keep )
		{
			if( !TP_MakeParentDirs( af->out_path ))
			{
				TP_SetExtractError( "Failed to create output directory." );
				return false;
			}
			af->fp = fopen( af->out_path, "wb" );
			if( !af->fp )
			{
				TP_SetExtractError( "Failed to open output file for writing." );
				return false;
			}
		}

		if( fsize == 0 )
		{
			if( !TP_FinalizeActiveFile( af ))
				return false;
			TP_SetI32( &g_tex.extract_files_done, TP_GetI32( &g_tex.extract_files_done ) + 1 );
			continue;
		}

		return true;
	}

	return true;
}

static qboolean TP_ConsumeOutput( const CSzArEx *db, UInt32 *cur_file, UInt32 end_file, tp_active_file_t *af, const Byte *buf, size_t size )
{
	size_t off = 0;

	while( off < size )
	{
		size_t chunk;

		if( af->rem == 0 )
		{
			if( !TP_OpenNextFile( db, cur_file, end_file, af ))
				return false;
			if( af->rem == 0 )
				break;
		}

		chunk = size - off;
		if( (uint64_t)chunk > af->rem )
			chunk = (size_t)af->rem;

		if( af->fp )
		{
			if( fwrite( buf + off, 1, chunk, af->fp ) != chunk )
			{
				TP_SetExtractError( "Disk write error (drive may be full)." );
				return false;
			}
		}

		if( af->keep && af->has_crc )
			af->crc = CrcUpdate( af->crc, buf + off, chunk );

		off += chunk;
		af->rem -= chunk;
		TP_AtomicStoreI64( &g_tex.extract_bytes_done, TP_GetI64( &g_tex.extract_bytes_done ) + (int64_t)chunk );

		if( af->rem == 0 )
		{
			if( !TP_FinalizeActiveFile( af ))
				return false;
			TP_SetI32( &g_tex.extract_files_done, TP_GetI32( &g_tex.extract_files_done ) + 1 );
		}
	}

	return true;
}

static qboolean TP_FlushTrailingZeroFiles( const CSzArEx *db, UInt32 *cur_file, UInt32 end_file, tp_active_file_t *af )
{
	if( af->rem != 0 )
	{
		TP_SetExtractError( "Archive folder ended before file completed." );
		return false;
	}

	return TP_OpenNextFile( db, cur_file, end_file, af ) && af->rem == 0 && *cur_file >= end_file;
}

static qboolean TP_ExtractFolderCopy( FILE *fp, const CSzArEx *db, UInt32 folder_idx, Byte *io_buf )
{
	UInt32 cur_file = db->FolderToFile[folder_idx];
	UInt32 end_file = db->FolderToFile[folder_idx + 1];
	UInt32 pack_idx = db->db.FoStartPackStreamIndex[folder_idx];
	UInt64 pack_pos = db->dataPos + db->db.PackPositions[pack_idx];
	UInt64 pack_rem = db->db.PackPositions[pack_idx + 1] - db->db.PackPositions[pack_idx];
	tp_active_file_t af;
	qboolean ok = false;

	memset( &af, 0, sizeof( af ));

	if( TP_FileSeek( fp, (int64_t)pack_pos, SEEK_SET ) != 0 )
	{
		TP_SetExtractError( "Failed to seek inside archive." );
		return false;
	}

	while( cur_file < end_file || af.rem > 0 )
	{
		size_t want, got;

		if( TP_AtomicLoadI32( &g_tex.cancel_extract ))
			goto cleanup;

		if( pack_rem == 0 )
			break;

		want = RT_TEXPACK_IO_BUF_SIZE;
		if( (uint64_t)want > pack_rem )
			want = (size_t)pack_rem;

		got = fread( io_buf, 1, want, fp );
		if( got == 0 )
		{
			TP_SetExtractError( "Unexpected EOF while reading archive." );
			goto cleanup;
		}

		pack_rem -= got;

		if( !TP_ConsumeOutput( db, &cur_file, end_file, &af, io_buf, got ))
			goto cleanup;
	}

	ok = TP_FlushTrailingZeroFiles( db, &cur_file, end_file, &af );

cleanup:
	TP_CloseActiveFile( &af );
	return ok;
}

static qboolean TP_ExtractFolderLzma2( FILE *fp, const CSzArEx *db, UInt32 folder_idx, Byte prop, Byte *in_buf, Byte *out_buf )
{
	UInt32 cur_file = db->FolderToFile[folder_idx];
	UInt32 end_file = db->FolderToFile[folder_idx + 1];
	UInt32 pack_idx = db->db.FoStartPackStreamIndex[folder_idx];
	UInt64 pack_pos = db->dataPos + db->db.PackPositions[pack_idx];
	UInt64 pack_rem = db->db.PackPositions[pack_idx + 1] - db->db.PackPositions[pack_idx];
	CLzma2Dec dec;
	tp_active_file_t af;
	size_t in_pos = 0;
	size_t in_size = 0;
	qboolean ok = false;

	memset( &af, 0, sizeof( af ));

	if( prop > 30 )
	{
		TP_SetExtractError( "Unsupported LZMA2 dictionary size." );
		return false;
	}

	if( TP_FileSeek( fp, (int64_t)pack_pos, SEEK_SET ) != 0 )
	{
		TP_SetExtractError( "Failed to seek inside archive." );
		return false;
	}

	Lzma2Dec_Construct( &dec );
	if( Lzma2Dec_Allocate( &dec, prop, &g_tp_alloc ) != SZ_OK )
	{
		TP_SetExtractError( "Out of memory allocating LZMA2 decoder." );
		return false;
	}
	Lzma2Dec_Init( &dec );

	while( cur_file < end_file || af.rem > 0 )
	{
		SizeT in_proc;
		SizeT out_proc;
		ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;
		SRes res;

		if( TP_AtomicLoadI32( &g_tex.cancel_extract ))
			goto cleanup;

		if( in_pos == in_size && pack_rem > 0 )
		{
			size_t want = RT_TEXPACK_IO_BUF_SIZE;
			if( (uint64_t)want > pack_rem )
				want = (size_t)pack_rem;
			in_size = fread( in_buf, 1, want, fp );
			in_pos = 0;
			if( in_size == 0 )
			{
				TP_SetExtractError( "Unexpected EOF while reading archive." );
				goto cleanup;
			}
			pack_rem -= in_size;
		}

		in_proc = in_size - in_pos;
		out_proc = RT_TEXPACK_IO_BUF_SIZE;
		res = Lzma2Dec_DecodeToBuf( &dec, out_buf, &out_proc, in_buf + in_pos, &in_proc, LZMA_FINISH_ANY, &status );
		in_pos += in_proc;

		if( res != SZ_OK )
		{
			TP_SetExtractError( "Corrupt LZMA2 data in archive." );
			goto cleanup;
		}

		if( out_proc > 0 )
		{
			if( !TP_ConsumeOutput( db, &cur_file, end_file, &af, out_buf, out_proc ))
				goto cleanup;
		}

		if( in_proc == 0 && out_proc == 0 )
		{
			if( status == LZMA_STATUS_FINISHED_WITH_MARK )
				break;
			if( pack_rem == 0 )
			{
				TP_SetExtractError( "Truncated LZMA2 stream in archive." );
				goto cleanup;
			}
		}
	}

	ok = TP_FlushTrailingZeroFiles( db, &cur_file, end_file, &af );

cleanup:
	TP_CloseActiveFile( &af );
	Lzma2Dec_Free( &dec, &g_tp_alloc );
	return ok;
}

static qboolean TP_Verify7zMagic( FILE *fp )
{
	Byte sig[6];
	static const Byte expected[6] = { 0x37, 0x7A, 0xBC, 0xAF, 0x27, 0x1C };

	if( TP_FileSeek( fp, 0, SEEK_SET ) != 0 )
		return false;

	if( fread( sig, 1, sizeof( sig ), fp ) != sizeof( sig ))
		return false;

	if( TP_FileSeek( fp, 0, SEEK_SET ) != 0 )
		return false;

	return memcmp( sig, expected, sizeof( expected )) == 0;
}

static qboolean TP_ExtractArchive( void )
{
	FILE *fp = NULL;
	tp_seek_stream_t seek_stream;
	CLookToRead2 look_stream;
	Byte *look_buf = NULL;
	Byte *in_buf = NULL;
	Byte *out_buf = NULL;
	CSzArEx db;
	qboolean db_open = false;
	qboolean ok = false;
	UInt32 fi;
	SRes res;

	g_tex.extract_error[0] = '\0';
	TP_RemoveDirRecursive( g_tex.tmp_dir );
	if( !TP_MkDirOne( g_tex.rt_dir ) || !TP_MkDirOne( g_tex.tmp_dir ))
	{
		TP_SetExtractError( "Failed to create temporary directory." );
		return false;
	}

	fp = fopen( g_tex.archive_path, "rb" );
	if( !fp )
	{
		TP_SetExtractError( "Failed to open downloaded archive." );
		return false;
	}

	if( !TP_Verify7zMagic( fp ))
	{
		TP_SetExtractError( "Downloaded file is not a valid .7z archive." );
		fclose( fp );
		return false;
	}

	look_buf = (Byte *)malloc( RT_TEXPACK_LOOK_BUF_SIZE );
	in_buf = (Byte *)malloc( RT_TEXPACK_IO_BUF_SIZE );
	out_buf = (Byte *)malloc( RT_TEXPACK_IO_BUF_SIZE );
	if( !look_buf || !in_buf || !out_buf )
	{
		TP_SetExtractError( "Out of memory allocating extraction buffers." );
		goto cleanup;
	}

	CrcGenerateTable();

	seek_stream.vt.Read = TP_SeekStreamRead;
	seek_stream.vt.Seek = TP_SeekStreamSeek;
	seek_stream.fp = fp;

	LookToRead2_CreateVTable( &look_stream, False );
	look_stream.buf = look_buf;
	look_stream.bufSize = RT_TEXPACK_LOOK_BUF_SIZE;
	look_stream.realStream = &seek_stream.vt;
	LookToRead2_INIT( &look_stream );

	SzArEx_Init( &db );
	res = SzArEx_Open( &db, &look_stream.vt, &g_tp_alloc, &g_tp_alloc );
	if( res != SZ_OK )
	{
		TP_SetExtractError( "Failed to parse .7z archive header." );
		goto cleanup;
	}
	db_open = true;

	TP_AtomicStoreI64( &g_tex.extract_bytes_done, 0 );
	TP_AtomicStoreI64( &g_tex.extract_bytes_total, (int64_t)db.UnpackPositions[db.NumFiles] );
	TP_SetI32( &g_tex.extract_files_done, 0 );
	TP_SetI32( &g_tex.extract_files_total, (int32_t)db.NumFiles );

	for( fi = 0; fi < db.db.NumFolders; fi++ )
	{
		CSzFolder folder;
		CSzData sd;
		const Byte *coder_data;

		if( TP_AtomicLoadI32( &g_tex.cancel_extract ))
			goto cleanup;

		if( db.FolderToFile[fi] >= db.FolderToFile[fi + 1] )
			continue;

		coder_data = db.db.CodersData + db.db.FoCodersOffsets[fi];
		sd.Data = coder_data;
		sd.Size = db.db.FoCodersOffsets[fi + 1] - db.db.FoCodersOffsets[fi];

		if( SzGetNextFolderItem( &folder, &sd ) != SZ_OK || sd.Size != 0 || folder.NumCoders != 1 || folder.NumPackStreams != 1 )
		{
			TP_SetExtractError( "Unsupported .7z folder layout." );
			goto cleanup;
		}

		if( folder.Coders[0].MethodID == RT_TEXPACK_METHOD_COPY )
		{
			if( !TP_ExtractFolderCopy( fp, &db, fi, in_buf ))
				goto cleanup;
		}
		else if( folder.Coders[0].MethodID == RT_TEXPACK_METHOD_LZMA2 && folder.Coders[0].PropsSize == 1 )
		{
			Byte prop = coder_data[folder.Coders[0].PropsOffset];
			if( !TP_ExtractFolderLzma2( fp, &db, fi, prop, in_buf, out_buf ))
				goto cleanup;
		}
		else
		{
			TP_SetExtractError( "Unsupported .7z compression codec." );
			goto cleanup;
		}
	}

	ok = true;

cleanup:
	if( db_open )
		SzArEx_Free( &db, &g_tp_alloc );
	free( out_buf );
	free( in_buf );
	free( look_buf );
	fclose( fp );

	if( !ok )
	{
		TP_RemoveDirRecursive( g_tex.tmp_dir );
		TP_DeleteFile( g_tex.archive_path );
		return false;
	}

	TP_RemoveDirRecursive( g_tex.final_dir );
	if( !TP_RenamePath( g_tex.tmp_dir, g_tex.final_dir ))
	{
		TP_SetExtractError( "Failed to finalize rt/mat_upscaled directory." );
		TP_RemoveDirRecursive( g_tex.tmp_dir );
		TP_DeleteFile( g_tex.archive_path );
		return false;
	}

	fp = fopen( g_tex.marker_path, "wb" );
	if( !fp )
	{
		TP_SetExtractError( "Failed to write install marker." );
		TP_DeleteFile( g_tex.archive_path );
		return false;
	}
	fputs( RT_TEXPACK_MARKER, fp );
	fclose( fp );

	TP_DeleteFile( g_tex.archive_path );
	return true;
}

#if XASH_WIN32
static DWORD WINAPI TP_ExtractThreadProc( LPVOID param )
{
	qboolean ok;
	(void)param;
	ok = TP_ExtractArchive();
	TP_AtomicStoreI32( &g_tex.extract_ok, ok ? 1 : 0 );
	TP_AtomicStoreI32( &g_tex.extract_done, 1 );
	return 0;
}
#else
static void *TP_ExtractThreadProc( void *param )
{
	qboolean ok;
	(void)param;
	ok = TP_ExtractArchive();
	TP_AtomicStoreI32( &g_tex.extract_ok, ok ? 1 : 0 );
	TP_AtomicStoreI32( &g_tex.extract_done, 1 );
	return NULL;
}
#endif

static void TP_SetState( int state, const char *msg )
{
	Cvar_FullSet( "rt_texpack_state", va( "%d", state ), FCVAR_READ_ONLY );
	if( msg )
		Cvar_FullSet( "rt_texpack_message", msg, FCVAR_READ_ONLY );
}

static void TP_RefreshInstalled( void )
{
	Cvar_FullSet( "rt_texpack_installed", TP_FileExists( g_tex.marker_path ) ? "1" : "0", FCVAR_READ_ONLY );
}

static void TP_OpenDialog( void )
{
	Cbuf_AddText( "menu_texpackdialog\n" );
}

static void TP_JoinExtractThread( void )
{
#if XASH_WIN32
	if( g_tex.thread )
	{
		WaitForSingleObject( g_tex.thread, INFINITE );
		CloseHandle( g_tex.thread );
		g_tex.thread = NULL;
	}
#else
	if( g_tex.thread_valid )
	{
		pthread_join( g_tex.thread, NULL );
		g_tex.thread_valid = false;
	}
#endif
	g_tex.extract_running = false;
}

static void TP_StartExtraction( void )
{
	TP_AtomicStoreI32( &g_tex.cancel_extract, 0 );
	TP_AtomicStoreI32( &g_tex.extract_done, 0 );
	TP_AtomicStoreI32( &g_tex.extract_ok, 0 );
	TP_AtomicStoreI64( &g_tex.extract_bytes_done, 0 );
	TP_AtomicStoreI64( &g_tex.extract_bytes_total, 0 );
	TP_SetI32( &g_tex.extract_files_done, 0 );
	TP_SetI32( &g_tex.extract_files_total, 0 );
	g_tex.ex_last_time = 0.0;

	Cvar_FullSet( "rt_texpack_progress", "0", FCVAR_READ_ONLY );
	TP_SetState( RT_TEX_EXTRACTING, "Preparing archive extraction..." );

#if XASH_WIN32
	g_tex.thread = CreateThread( NULL, 0, TP_ExtractThreadProc, NULL, 0, NULL );
	if( !g_tex.thread )
	{
		TP_DeleteFile( g_tex.archive_path );
		TP_SetState( RT_TEX_ERROR, "Failed to start extraction thread." );
		return;
	}
#else
	if( pthread_create( &g_tex.thread, NULL, TP_ExtractThreadProc, NULL ) != 0 )
	{
		TP_DeleteFile( g_tex.archive_path );
		TP_SetState( RT_TEX_ERROR, "Failed to start extraction thread." );
		return;
	}
	g_tex.thread_valid = true;
#endif
	g_tex.extract_running = true;
}

static void TP_OnDownloadProgress( int64_t downloaded, int64_t total, void *userdata )
{
	double now = host.realtime;
	float frac;

	(void)userdata;

	if( total <= 0 )
		total = RT_TEXPACK_EST_BYTES;

	if( downloaded < total && now - g_tex.dl_last_time < 0.1 && ( downloaded - g_tex.dl_last_bytes ) < ( total / 200 ))
		return;

	g_tex.dl_last_time = now;
	g_tex.dl_last_bytes = downloaded;

	frac = (float)((double)downloaded / (double)total );
	if( frac < 0.0f ) frac = 0.0f;
	if( frac > 1.0f ) frac = 1.0f;

	Cvar_FullSet( "rt_texpack_progress", va( "%.4f", frac ), FCVAR_READ_ONLY );
	Cvar_FullSet( "rt_texpack_message", va( "Downloading Half-Life: ReSrced (%.1f / %.1f MB)", (double)downloaded / ( 1024.0 * 1024.0 ), (double)total / ( 1024.0 * 1024.0 )), FCVAR_READ_ONLY );
}

static void TP_OnDownloadDone( const char *url, qboolean success, void *userdata )
{
	(void)url;
	(void)userdata;

	g_tex.dl_handle = NULL;

	if( !success )
	{
		TP_DeleteFile( g_tex.part_path );
		Cvar_FullSet( "rt_texpack_progress", "0", FCVAR_READ_ONLY );
		TP_SetState( RT_TEX_ERROR, "Download failed or was cancelled." );
		return;
	}

	Cvar_FullSet( "rt_texpack_progress", "1", FCVAR_READ_ONLY );
	g_tex.dl_pending_extract = true;
}

static void TP_ResolvePaths( void )
{
	char bin_dir[MAX_SYSPATH];
	char *slash;

#if XASH_WIN32
	GetModuleFileNameA( NULL, g_tex.exe_path, sizeof( g_tex.exe_path ));
#else
	ssize_t len = readlink( "/proc/self/exe", g_tex.exe_path, sizeof( g_tex.exe_path ) - 1 );
	if( len > 0 )
		g_tex.exe_path[len] = '\0';
	else
		g_tex.exe_path[0] = '\0';
#endif

	Q_strncpy( bin_dir, g_tex.exe_path, sizeof( bin_dir ));

	slash = strrchr( bin_dir, TP_SEP );
	if( slash )
		*slash = '\0';

	slash = strrchr( bin_dir, TP_SEP );
	if( slash && !Q_stricmp( slash + 1, "rt_bin" ))
		*slash = '\0';

	Q_strncpy( g_tex.hl_root, bin_dir, sizeof( g_tex.hl_root ));
	Q_snprintf( g_tex.rt_dir, sizeof( g_tex.rt_dir ), "%s%crt", g_tex.hl_root, TP_SEP );
	Q_snprintf( g_tex.part_path, sizeof( g_tex.part_path ), "%s%cresrced.7z.part", g_tex.rt_dir, TP_SEP );
	Q_snprintf( g_tex.archive_path, sizeof( g_tex.archive_path ), "%s%cresrced.7z", g_tex.rt_dir, TP_SEP );
	Q_snprintf( g_tex.tmp_dir, sizeof( g_tex.tmp_dir ), "%s%cmat_upscaled_tmp", g_tex.rt_dir, TP_SEP );
	Q_snprintf( g_tex.final_dir, sizeof( g_tex.final_dir ), "%s%cmat_upscaled", g_tex.rt_dir, TP_SEP );
	Q_snprintf( g_tex.marker_path, sizeof( g_tex.marker_path ), "%s%c.installed", g_tex.final_dir, TP_SEP );
}

static void CL_TexPackToggle_f( void )
{
	qboolean installed;

	if( g_tex.dl_handle || g_tex.dl_pending_extract || g_tex.extract_running )
	{
		TP_OpenDialog();
		return;
	}

	TP_RefreshInstalled();
	installed = TP_FileExists( g_tex.marker_path );

	if( rt_upscaled_textures.value != 0.0f && installed )
	{
		Cvar_DirectSetValue( &rt_upscaled_textures, 0.0f );
		Host_WriteVideoConfig();
		TP_SetState( RT_TEX_RESTART_READY, "Upscaled textures disabled.\nRestart the game to apply changes." );
		TP_OpenDialog();
		return;
	}

	if( installed )
	{
		Cvar_DirectSetValue( &rt_upscaled_textures, 1.0f );
		Host_WriteVideoConfig();
		TP_SetState( RT_TEX_RESTART_READY, "Upscaled textures enabled.\nRestart the game to apply changes." );
		TP_OpenDialog();
		return;
	}

	Cvar_FullSet( "rt_texpack_progress", "0", FCVAR_READ_ONLY );
	TP_SetState( RT_TEX_CONFIRM, "Download Half-Life: ReSrced upscaled textures?\n~205 MB download, ~1.7 GB extracted.\nCredits: Leaufai (ModDB)." );
	TP_OpenDialog();
}

static void CL_TexPackDownload_f( void )
{
	if( g_tex.dl_handle || g_tex.dl_pending_extract || g_tex.extract_running )
		return;

	if( !TP_CheckFreeSpace( g_tex.rt_dir, RT_TEXPACK_MIN_FREE_BYTES ))
	{
		TP_SetState( RT_TEX_ERROR, "Not enough free disk space (need at least 2.5 GB)." );
		return;
	}

	TP_DeleteFile( g_tex.part_path );
	TP_DeleteFile( g_tex.archive_path );
	g_tex.dl_last_bytes = 0;
	g_tex.dl_last_time = 0.0;

	Cvar_FullSet( "rt_texpack_progress", "0", FCVAR_READ_ONLY );
	TP_SetState( RT_TEX_DOWNLOADING, "Connecting to download Half-Life: ReSrced..." );

	g_tex.dl_handle = HTTP_DownloadToPath( RT_TEXPACK_URL, g_tex.part_path, TP_OnDownloadProgress, TP_OnDownloadDone, NULL );
	if( !g_tex.dl_handle )
		TP_SetState( RT_TEX_ERROR, "Failed to start texture pack download." );
}

static void CL_TexPackCancel_f( void )
{
	if( g_tex.dl_handle )
	{
		HTTP_CancelDownload( g_tex.dl_handle );
		g_tex.dl_handle = NULL;
		TP_DeleteFile( g_tex.part_path );
		Cvar_FullSet( "rt_texpack_progress", "0", FCVAR_READ_ONLY );
		TP_SetState( RT_TEX_IDLE, "" );
		return;
	}

	if( g_tex.extract_running )
	{
		TP_AtomicStoreI32( &g_tex.cancel_extract, 1 );
		TP_SetState( RT_TEX_EXTRACTING, "Cancelling extraction..." );
		return;
	}

	TP_SetState( RT_TEX_IDLE, "" );
}

static void CL_TexPackRestart_f( void )
{
	if( g_tex.dl_handle || g_tex.dl_pending_extract || g_tex.extract_running )
		return;

	Host_WriteVideoConfig();
	Host_WriteConfig();

#if XASH_WIN32
	{
		char cmdline[4096];
		const char *orig_cmd = GetCommandLineA();
		const char *args = "";
		STARTUPINFOA si;
		PROCESS_INFORMATION pi;

		if( orig_cmd )
		{
			if( orig_cmd[0] == '"' )
			{
				const char *q = strchr( orig_cmd + 1, '"' );
				if( q )
					args = q + 1;
			}
			else
			{
				const char *sp = strchr( orig_cmd, ' ' );
				if( sp )
					args = sp + 1;
			}
			while( *args == ' ' )
				args++;
		}

		if( args[0] )
			Q_snprintf( cmdline, sizeof( cmdline ), "\"%s\" %s", g_tex.exe_path, args );
		else
			Q_snprintf( cmdline, sizeof( cmdline ), "\"%s\"", g_tex.exe_path );

		memset( &si, 0, sizeof( si ));
		si.cb = sizeof( si );
		memset( &pi, 0, sizeof( pi ));

		if( !CreateProcessA( g_tex.exe_path, cmdline, NULL, NULL, FALSE, 0, NULL, g_tex.hl_root, &si, &pi ))
		{
			TP_SetState( RT_TEX_ERROR, "Failed to relaunch game. Please restart manually." );
			return;
		}

		CloseHandle( pi.hThread );
		CloseHandle( pi.hProcess );
	}
#else
	{
		char cmdbuf[4096];
		char *argv[128];
		int argc = 0;
		FILE *fp;
		size_t n = 0;
		pid_t pid;

		argv[argc++] = g_tex.exe_path;
		fp = fopen( "/proc/self/cmdline", "rb" );
		if( fp )
		{
			n = fread( cmdbuf, 1, sizeof( cmdbuf ) - 1, fp );
			fclose( fp );
			cmdbuf[n] = '\0';
			if( n > 0 )
			{
				size_t pos = strlen( cmdbuf ) + 1;
				while( pos < n && argc < 127 )
				{
					argv[argc++] = cmdbuf + pos;
					pos += strlen( cmdbuf + pos ) + 1;
				}
			}
		}
		argv[argc] = NULL;

		pid = fork();
		if( pid < 0 )
		{
			TP_SetState( RT_TEX_ERROR, "Failed to relaunch game. Please restart manually." );
			return;
		}
		if( pid == 0 )
		{
			setsid();
			if( chdir( g_tex.hl_root ) != 0 )
				_exit( 127 );
			execv( g_tex.exe_path, argv );
			_exit( 127 );
		}
	}
#endif

	Sys_Quit( "rt_texpack_restart" );
}

void CL_TexPackInit( void )
{
	if( Host_IsDedicated() || g_tex.inited )
		return;

	memset( &g_tex, 0, sizeof( g_tex ));
	TP_ResolvePaths();

	Cvar_RegisterVariable( &rt_upscaled_textures );
	Cvar_RegisterVariable( &rt_texpack_installed );
	Cvar_RegisterVariable( &rt_texpack_state );
	Cvar_RegisterVariable( &rt_texpack_progress );
	Cvar_RegisterVariable( &rt_texpack_message );

	TP_RefreshInstalled();

	Cmd_AddCommand( "rt_texpack_toggle", CL_TexPackToggle_f, "toggle upscaled textures pack" );
	Cmd_AddCommand( "rt_texpack_download", CL_TexPackDownload_f, "download and install upscaled textures pack" );
	Cmd_AddCommand( "rt_texpack_cancel", CL_TexPackCancel_f, "cancel upscaled textures download or extraction" );
	Cmd_AddCommand( "rt_texpack_restart", CL_TexPackRestart_f, "save config and restart game to apply texture pack" );

	g_tex.inited = true;
}

void CL_TexPackFrame( void )
{
	if( !g_tex.inited )
		return;

	if( g_tex.dl_pending_extract )
	{
		FILE *fp;
		g_tex.dl_pending_extract = false;

		fp = fopen( g_tex.part_path, "rb" );
		if( !fp || !TP_Verify7zMagic( fp ))
		{
			if( fp ) fclose( fp );
			TP_DeleteFile( g_tex.part_path );
			Cvar_FullSet( "rt_texpack_progress", "0", FCVAR_READ_ONLY );
			TP_SetState( RT_TEX_ERROR, "Downloaded file is not a valid .7z archive." );
			return;
		}
		fclose( fp );

		if( !TP_RenamePath( g_tex.part_path, g_tex.archive_path ))
		{
			TP_DeleteFile( g_tex.part_path );
			Cvar_FullSet( "rt_texpack_progress", "0", FCVAR_READ_ONLY );
			TP_SetState( RT_TEX_ERROR, "Failed to move downloaded archive." );
			return;
		}

		TP_StartExtraction();
		return;
	}

	if( g_tex.extract_running )
	{
		if( TP_AtomicLoadI32( &g_tex.extract_done ))
		{
			qboolean ok = TP_AtomicLoadI32( &g_tex.extract_ok ) != 0;
			qboolean cancelled = TP_AtomicLoadI32( &g_tex.cancel_extract ) != 0;
			TP_JoinExtractThread();
			TP_RefreshInstalled();

			if( ok )
			{
				Cvar_FullSet( "rt_texpack_progress", "1", FCVAR_READ_ONLY );
				Cvar_DirectSetValue( &rt_upscaled_textures, 1.0f );
				Host_WriteVideoConfig();
				TP_SetState( RT_TEX_RESTART_READY, "Upscaled textures installed!\nRestart the game to apply changes." );
			}
			else if( cancelled )
			{
				Cvar_FullSet( "rt_texpack_progress", "0", FCVAR_READ_ONLY );
				TP_SetState( RT_TEX_IDLE, "" );
			}
			else
			{
				Cvar_FullSet( "rt_texpack_progress", "0", FCVAR_READ_ONLY );
				TP_SetState( RT_TEX_ERROR, g_tex.extract_error[0] ? g_tex.extract_error : "Extraction failed." );
			}
		}
		else if( !TP_AtomicLoadI32( &g_tex.cancel_extract ) && host.realtime - g_tex.ex_last_time >= 0.1 )
		{
			int64_t done = TP_GetI64( &g_tex.extract_bytes_done );
			int64_t total = TP_GetI64( &g_tex.extract_bytes_total );
			int32_t fdone = TP_GetI32( &g_tex.extract_files_done );
			int32_t ftotal = TP_GetI32( &g_tex.extract_files_total );
			g_tex.ex_last_time = host.realtime;

			if( total > 0 )
			{
				float frac = (float)((double)done / (double)total );
				if( frac < 0.0f ) frac = 0.0f;
				if( frac > 1.0f ) frac = 1.0f;
				Cvar_FullSet( "rt_texpack_progress", va( "%.4f", frac ), FCVAR_READ_ONLY );
				Cvar_FullSet( "rt_texpack_message", va( "Extracting (%d / %d files, %.0f%%)", fdone, ftotal, frac * 100.0f ), FCVAR_READ_ONLY );
			}
		}
	}
}

void CL_TexPackShutdown( void )
{
	if( !g_tex.inited )
		return;

	if( g_tex.dl_handle )
	{
		HTTP_CancelDownload( g_tex.dl_handle );
		g_tex.dl_handle = NULL;
		TP_DeleteFile( g_tex.part_path );
	}

	if( g_tex.extract_running )
	{
		TP_AtomicStoreI32( &g_tex.cancel_extract, 1 );
		TP_JoinExtractThread();
	}

	g_tex.inited = false;
}

#endif
