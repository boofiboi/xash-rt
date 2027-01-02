#include "common.h"
#include "client.h"
#include "net_ws.h"
#include "cl_updater.h"

#if XASH_RAYTRACING && XASH_WIN32 && !XASH_DEDICATED

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psa/crypto.h>

#define RT_UPDATE_API_URL "https://api.github.com/repos/boofiboi/xash-rt/releases/latest"
#define RT_UPDATE_RELEASES_URL "https://github.com/boofiboi/xash-rt/releases/latest"
#define RT_UPDATE_URL_PREFIX "https://github.com/boofiboi/xash-rt/"

#ifndef XASH_RT_VERSION
#define XASH_RT_VERSION "0.0.0"
#endif

enum
{
	RT_UPD_IDLE = 0,
	RT_UPD_CHECKING = 1,
	RT_UPD_UP_TO_DATE = 2,
	RT_UPD_AVAILABLE = 3,
	RT_UPD_DOWNLOADING = 4,
	RT_UPD_VERIFYING = 5,
	RT_UPD_ERROR = 6
};

typedef struct
{
	int major;
	int minor;
	int patch;
	qboolean prerelease;
} rt_semver_t;

static CVAR_DEFINE_AUTO( rt_update_check, "1", FCVAR_ARCHIVE | FCVAR_PRIVILEGED, "check for stable updates on launch" );
static CVAR_DEFINE_AUTO( rt_update_skip, "", FCVAR_ARCHIVE | FCVAR_PRIVILEGED, "skip notification for this release tag" );
static CVAR_DEFINE_AUTO( rt_update_last_version, "", FCVAR_ARCHIVE | FCVAR_PRIVILEGED, "last launched build release tag" );
static CVAR_DEFINE_AUTO( rt_update_state, "0", FCVAR_READ_ONLY, "current updater state" );
static CVAR_DEFINE_AUTO( rt_update_progress, "0", FCVAR_READ_ONLY, "current update download progress" );
static CVAR_DEFINE_AUTO( rt_update_version, "", FCVAR_READ_ONLY, "latest available release tag" );
static CVAR_DEFINE_AUTO( rt_update_url, RT_UPDATE_RELEASES_URL, FCVAR_READ_ONLY, "release notes url" );
static CVAR_DEFINE_AUTO( rt_update_current, XASH_RT_VERSION, FCVAR_READ_ONLY, "current build release tag" );
static CVAR_DEFINE_AUTO( rt_update_message, "", FCVAR_READ_ONLY, "current updater status message" );

static struct
{
	qboolean inited;
	qboolean auto_checked;
	qboolean checked_notes;
	qboolean manual_check;
	qboolean checking;
	qboolean fetching_sha;
	qboolean pending_verify;
	void *dl_handle;
	char latest_tag[64];
	char release_url[512];
	char asset_url[1024];
	char sha_url[1024];
	char expected_sha256[65];
	int64_t asset_size;
	char hl_root[MAX_SYSPATH];
	char exe_path[MAX_SYSPATH];
	char part_path[MAX_SYSPATH];
	char zip_path[MAX_SYSPATH];
	char notes_path[MAX_SYSPATH];
} g_upd;

static void CL_UpdaterSetState( int state, const char *msg )
{
	Cvar_FullSet( "rt_update_state", va( "%d", state ), FCVAR_READ_ONLY );
	if( msg )
		Cvar_FullSet( "rt_update_message", msg, FCVAR_READ_ONLY );
}

static qboolean CL_UpdaterParseSemver( const char *tag, rt_semver_t *out )
{
	const char *p = tag;
	char *end;

	if( !tag || !tag[0] )
		return false;

	if( *p == 'v' || *p == 'V' )
		p++;

	if( !isdigit((unsigned char)*p ))
		return false;

	out->major = (int)strtol( p, &end, 10 );
	out->minor = 0;
	out->patch = 0;
	out->prerelease = false;
	p = end;

	if( *p == '.' )
	{
		p++;
		out->minor = (int)strtol( p, &end, 10 );
		p = end;
	}

	if( *p == '.' )
	{
		p++;
		out->patch = (int)strtol( p, &end, 10 );
		p = end;
	}

	if( *p == '-' )
	{
		const char *dash = p + 1;
		if( !isdigit((unsigned char)*dash ))
			out->prerelease = true;
		else
		{
			const char *g = strstr( dash, "-g" );
			if( !g )
				out->prerelease = true;
		}
	}

	return true;
}

static int CL_UpdaterCompareSemver( const rt_semver_t *a, const rt_semver_t *b )
{
	if( a->major != b->major ) return ( a->major > b->major ) ? 1 : -1;
	if( a->minor != b->minor ) return ( a->minor > b->minor ) ? 1 : -1;
	if( a->patch != b->patch ) return ( a->patch > b->patch ) ? 1 : -1;
	if( a->prerelease != b->prerelease ) return a->prerelease ? -1 : 1;
	return 0;
}

static const char *CL_UpdaterFindJsonString( const char *json, const char *end, const char *key, char *out, size_t out_size )
{
	char needle[128];
	const char *p;
	size_t n = 0;

	Q_snprintf( needle, sizeof( needle ), "\"%s\"", key );
	p = json;

	while( p && ( !end || p < end ))
	{
		p = Q_strstr( p, needle );
		if( !p || ( end && p >= end ))
			return NULL;

		p += Q_strlen( needle );
		while( *p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' )
			p++;

		if( *p != ':' )
			continue;

		p++;
		while( *p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' )
			p++;

		if( *p != '"' )
			return NULL;

		p++;
		while( *p && *p != '"' && n + 1 < out_size && ( !end || p < end ))
		{
			if( *p == '\\' && p[1] )
			{
				p++;
				out[n++] = *p++;
			}
			else
			{
				out[n++] = *p++;
			}
		}

		out[n] = '\0';
		return p;
	}

	return NULL;
}

static qboolean CL_UpdaterFindJsonInt64( const char *json, const char *end, const char *key, int64_t *out )
{
	char needle[128];
	const char *p;

	Q_snprintf( needle, sizeof( needle ), "\"%s\"", key );
	p = Q_strstr( json, needle );
	if( !p || ( end && p >= end ))
		return false;

	p += Q_strlen( needle );
	while( *p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' )
		p++;

	if( *p != ':' )
		return false;

	p++;
	while( *p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' )
		p++;

	if( !isdigit((unsigned char)*p ))
		return false;

	*out = _strtoi64( p, NULL, 10 );
	return true;
}

static qboolean CL_UpdaterIsValidHex64( const char *s )
{
	int i;

	if( !s || Q_strlen( s ) != 64 )
		return false;

	for( i = 0; i < 64; i++ )
	{
		if( !isxdigit((unsigned char)s[i] ))
			return false;
	}

	return true;
}

static const char *CL_UpdaterFindObjectEnd( const char *start )
{
	const char *p = start;
	int depth = 0;
	qboolean in_str = false;

	while( *p )
	{
		if( in_str )
		{
			if( *p == '\\' && p[1] )
				p += 2;
			else if( *p == '"' )
			{
				in_str = false;
				p++;
			}
			else
				p++;
			continue;
		}

		if( *p == '"' )
			in_str = true;
		else if( *p == '{' )
			depth++;
		else if( *p == '}' )
		{
			depth--;
			if( depth == 0 )
				return p;
		}
		p++;
	}

	return NULL;
}

static void CL_UpdaterParseReleaseAssets( const char *json )
{
	const char *assets = Q_strstr( json, "\"assets\"" );
	const char *p;
	qboolean matched_win = false;

	g_upd.asset_url[0] = '\0';
	g_upd.sha_url[0] = '\0';
	g_upd.expected_sha256[0] = '\0';
	g_upd.asset_size = 0;

	if( !assets )
		return;

	p = Q_strchr( assets, '[' );
	if( !p )
		return;
	p++;

	while( *p )
	{
		while( *p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ',' )
			p++;

		if( *p == ']' || !*p )
			break;

		if( *p != '{' )
			break;

		const char *obj_start = p;
		const char *obj_end = CL_UpdaterFindObjectEnd( obj_start );
		if( !obj_end )
			break;

		char url[1024];
		char name[256];
		char digest[128];
		int64_t sz = 0;

		url[0] = '\0';
		name[0] = '\0';
		digest[0] = '\0';

		CL_UpdaterFindJsonString( obj_start, obj_end, "name", name, sizeof( name ));
		CL_UpdaterFindJsonString( obj_start, obj_end, "browser_download_url", url, sizeof( url ));
		CL_UpdaterFindJsonString( obj_start, obj_end, "digest", digest, sizeof( digest ));
		CL_UpdaterFindJsonInt64( obj_start, obj_end, "size", &sz );

		if( name[0] && url[0] )
		{
			size_t nlen = Q_strlen( name );
			if( nlen > 4 && !Q_stricmp( name + nlen - 4, ".zip" ))
			{
				qboolean is_win = ( Q_stristr( name, "win" ) != NULL );
				if( !g_upd.asset_url[0] || ( is_win && !matched_win ))
				{
					Q_strncpy( g_upd.asset_url, url, sizeof( g_upd.asset_url ));
					g_upd.asset_size = sz;
					g_upd.expected_sha256[0] = '\0';
					matched_win = is_win;

					if( !Q_strnicmp( digest, "sha256:", 7 ) && CL_UpdaterIsValidHex64( digest + 7 ))
						Q_strncpy( g_upd.expected_sha256, digest + 7, sizeof( g_upd.expected_sha256 ));
				}
			}
			else if( nlen > 7 && !Q_stricmp( name + nlen - 7, ".sha256" ) && !g_upd.sha_url[0] )
			{
				Q_strncpy( g_upd.sha_url, url, sizeof( g_upd.sha_url ));
			}
		}

		p = obj_end + 1;
	}
}

static void CL_UpdaterOpenMenuDialog( void )
{
	Cbuf_AddText( "menu_updatedialog\n" );
}

static void CL_UpdaterOnShaResponse( const char *url, qboolean success, const byte *data, size_t size, void *userdata )
{
	char hex[65];
	const char *p;
	size_t i = 0;

	(void)url;
	(void)userdata;

	g_upd.fetching_sha = false;
	g_upd.checking = false;

	if( !success || !data || size < 64 )
	{
		CL_UpdaterSetState( RT_UPD_ERROR, "Failed to fetch SHA-256 checksum." );
		if( g_upd.manual_check )
			CL_UpdaterOpenMenuDialog();
		return;
	}

	p = (const char *)data;
	while( (size_t)( p - (const char *)data ) < size && ( *p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' ))
		p++;

	while( (size_t)( p - (const char *)data ) < size && i < 64 && isxdigit((unsigned char)*p ))
		hex[i++] = *p++;

	hex[i] = '\0';

	if( !CL_UpdaterIsValidHex64( hex ))
	{
		CL_UpdaterSetState( RT_UPD_ERROR, "Invalid SHA-256 checksum format." );
		if( g_upd.manual_check )
			CL_UpdaterOpenMenuDialog();
		return;
	}

	Q_strncpy( g_upd.expected_sha256, hex, sizeof( g_upd.expected_sha256 ));

	Cvar_FullSet( "rt_update_version", g_upd.latest_tag, FCVAR_READ_ONLY );
	if( g_upd.asset_size > 0 )
		CL_UpdaterSetState( RT_UPD_AVAILABLE, va( "Update %s available (%.1f MB)", g_upd.latest_tag, (double)g_upd.asset_size / ( 1024.0 * 1024.0 )));
	else
		CL_UpdaterSetState( RT_UPD_AVAILABLE, va( "Update %s available", g_upd.latest_tag ));

	if( g_upd.manual_check || Q_stricmp( rt_update_skip.string, g_upd.latest_tag ))
		CL_UpdaterOpenMenuDialog();
}

static void CL_UpdaterOnCheckResponse( const char *url, qboolean success, const byte *data, size_t size, void *userdata )
{
	char json_tag[64];
	rt_semver_t cur_ver, new_ver;

	(void)url;
	(void)userdata;

	if( !success || !data || size == 0 )
	{
		g_upd.checking = false;
		CL_UpdaterSetState( RT_UPD_ERROR, "Failed to reach GitHub releases." );
		if( g_upd.manual_check )
			CL_UpdaterOpenMenuDialog();
		return;
	}

	char *json = Mem_Malloc( host.mempool, size + 1 );
	memcpy( json, data, size );
	json[size] = '\0';

	json_tag[0] = '\0';
	g_upd.release_url[0] = '\0';
	{
		const char *assets_pos = Q_strstr( json, "\"assets\"" );
		CL_UpdaterFindJsonString( json, NULL, "tag_name", json_tag, sizeof( json_tag ));
		CL_UpdaterFindJsonString( json, assets_pos, "html_url", g_upd.release_url, sizeof( g_upd.release_url ));
	}
	CL_UpdaterParseReleaseAssets( json );
	Mem_Free( json );

	if( Q_strnicmp( g_upd.release_url, RT_UPDATE_URL_PREFIX, Q_strlen( RT_UPDATE_URL_PREFIX )))
		Q_strncpy( g_upd.release_url, RT_UPDATE_RELEASES_URL, sizeof( g_upd.release_url ));
	Cvar_FullSet( "rt_update_url", g_upd.release_url, FCVAR_READ_ONLY );

	if( !json_tag[0] || !CL_UpdaterParseSemver( json_tag, &new_ver ))
	{
		g_upd.checking = false;
		CL_UpdaterSetState( RT_UPD_ERROR, "Could not parse latest release version." );
		if( g_upd.manual_check )
			CL_UpdaterOpenMenuDialog();
		return;
	}

	Q_strncpy( g_upd.latest_tag, json_tag, sizeof( g_upd.latest_tag ));

	if( CL_UpdaterParseSemver( XASH_RT_VERSION, &cur_ver ) && CL_UpdaterCompareSemver( &new_ver, &cur_ver ) <= 0 )
	{
		g_upd.checking = false;
		Cvar_FullSet( "rt_update_version", json_tag, FCVAR_READ_ONLY );
		CL_UpdaterSetState( RT_UPD_UP_TO_DATE, va( "Up to date (%s)", XASH_RT_VERSION ));
		if( g_upd.manual_check )
			CL_UpdaterOpenMenuDialog();
		return;
	}

	if( !g_upd.asset_url[0] )
	{
		g_upd.checking = false;
		CL_UpdaterSetState( RT_UPD_ERROR, va( "Release %s has no zip asset.", g_upd.latest_tag ));
		if( g_upd.manual_check )
			CL_UpdaterOpenMenuDialog();
		return;
	}

	if( !g_upd.expected_sha256[0] )
	{
		if( g_upd.sha_url[0] )
		{
			g_upd.fetching_sha = true;
			if( HTTP_GetToMemory( g_upd.sha_url, CL_UpdaterOnShaResponse, NULL ))
				return;
			g_upd.fetching_sha = false;
		}

		g_upd.checking = false;
		CL_UpdaterSetState( RT_UPD_ERROR, va( "Release %s is missing SHA-256 digest.", g_upd.latest_tag ));
		if( g_upd.manual_check )
			CL_UpdaterOpenMenuDialog();
		return;
	}

	g_upd.checking = false;
	Cvar_FullSet( "rt_update_version", g_upd.latest_tag, FCVAR_READ_ONLY );
	if( g_upd.asset_size > 0 )
		CL_UpdaterSetState( RT_UPD_AVAILABLE, va( "Update %s available (%.1f MB)", g_upd.latest_tag, (double)g_upd.asset_size / ( 1024.0 * 1024.0 )));
	else
		CL_UpdaterSetState( RT_UPD_AVAILABLE, va( "Update %s available", g_upd.latest_tag ));

	if( g_upd.manual_check || Q_stricmp( rt_update_skip.string, g_upd.latest_tag ))
		CL_UpdaterOpenMenuDialog();
}

static void CL_UpdaterStartCheck( qboolean manual )
{
	if( g_upd.checking || g_upd.dl_handle || g_upd.pending_verify )
	{
		if( manual )
			CL_UpdaterOpenMenuDialog();
		return;
	}

	g_upd.manual_check = manual;
	g_upd.checking = true;
	CL_UpdaterSetState( RT_UPD_CHECKING, "Checking for updates..." );

	if( manual )
		CL_UpdaterOpenMenuDialog();

	if( !HTTP_GetToMemory( RT_UPDATE_API_URL, CL_UpdaterOnCheckResponse, NULL ))
	{
		g_upd.checking = false;
		CL_UpdaterSetState( RT_UPD_ERROR, "Failed to start update check." );
	}
}

static void CL_UpdaterOnProgress( int64_t downloaded, int64_t total, void *userdata )
{
	(void)userdata;

	if( total <= 0 && g_upd.asset_size > 0 )
		total = g_upd.asset_size;

	if( total > 0 )
	{
		float frac = (float)((double)downloaded / (double)total );
		if( frac > 1.0f ) frac = 1.0f;
		Cvar_FullSet( "rt_update_progress", va( "%.4f", frac ), FCVAR_READ_ONLY );
		Cvar_FullSet( "rt_update_message", va( "Downloading %s (%.1f / %.1f MB)", g_upd.latest_tag, (double)downloaded / ( 1024.0 * 1024.0 ), (double)total / ( 1024.0 * 1024.0 )), FCVAR_READ_ONLY );
	}
	else
	{
		Cvar_FullSet( "rt_update_message", va( "Downloading %s (%.1f MB)", g_upd.latest_tag, (double)downloaded / ( 1024.0 * 1024.0 )), FCVAR_READ_ONLY );
	}
}

static void CL_UpdaterOnDownloadDone( const char *url, qboolean success, void *userdata )
{
	(void)url;
	(void)userdata;

	g_upd.dl_handle = NULL;

	if( !success )
	{
		DeleteFileA( g_upd.part_path );
		Cvar_FullSet( "rt_update_progress", "0", FCVAR_READ_ONLY );
		CL_UpdaterSetState( RT_UPD_ERROR, "Download failed or cancelled." );
		return;
	}

	Cvar_FullSet( "rt_update_progress", "1", FCVAR_READ_ONLY );
	CL_UpdaterSetState( RT_UPD_VERIFYING, "Verifying SHA-256..." );
	g_upd.pending_verify = true;
}

static qboolean CL_UpdaterVerifyFileSha256( const char *path, const char *expected_hex )
{
	FILE *fp;
	psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
	byte buf[65536];
	byte hash[32];
	size_t hash_len = 0;
	size_t n;
	char actual_hex[65];
	int i;

	if( !CL_UpdaterIsValidHex64( expected_hex ))
		return false;

	fp = fopen( path, "rb" );
	if( !fp )
		return false;

	if( psa_hash_setup( &op, PSA_ALG_SHA_256 ) != PSA_SUCCESS )
	{
		fclose( fp );
		return false;
	}

	while(( n = fread( buf, 1, sizeof( buf ), fp )) > 0 )
	{
		if( psa_hash_update( &op, buf, n ) != PSA_SUCCESS )
		{
			psa_hash_abort( &op );
			fclose( fp );
			return false;
		}
	}

	fclose( fp );

	if( psa_hash_finish( &op, hash, sizeof( hash ), &hash_len ) != PSA_SUCCESS || hash_len != 32 )
	{
		psa_hash_abort( &op );
		return false;
	}

	for( i = 0; i < 32; i++ )
		Q_snprintf( actual_hex + i * 2, 3, "%02x", hash[i] );
	actual_hex[64] = '\0';

	return !Q_stricmp( actual_hex, expected_hex );
}

static void CL_UpdaterLaunchHelper( void )
{
	char src_helper[MAX_SYSPATH];
	char tmp_dir[MAX_SYSPATH];
	char tmp_helper[MAX_SYSPATH];
	char cmdline[4096];
	const char *orig_cmd;
	const char *args = "";
	STARTUPINFOA si;
	PROCESS_INFORMATION pi;

	Q_snprintf( src_helper, sizeof( src_helper ), "%s\\rt_bin\\rt_updater.exe", g_upd.hl_root );
	if( !GetTempPathA( sizeof( tmp_dir ), tmp_dir ))
	{
		CL_UpdaterSetState( RT_UPD_ERROR, "Failed to get temp directory." );
		return;
	}

	Q_snprintf( tmp_helper, sizeof( tmp_helper ), "%srt_updater.exe", tmp_dir );
	if( !CopyFileA( src_helper, tmp_helper, FALSE ))
	{
		CL_UpdaterSetState( RT_UPD_ERROR, "rt_updater.exe not found in rt_bin." );
		return;
	}

	MoveFileExA( g_upd.part_path, g_upd.zip_path, MOVEFILE_REPLACE_EXISTING );

	{
		FILE *nfp = fopen( g_upd.notes_path, "wb" );
		if( nfp )
		{
			const char *url = g_upd.release_url[0] ? g_upd.release_url : RT_UPDATE_RELEASES_URL;
			fputs( url, nfp );
			fclose( nfp );
		}
	}

	orig_cmd = GetCommandLineA();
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
	{
		Q_snprintf( cmdline, sizeof( cmdline ),
			"\"%s\" --pid %lu --zip \"%s\" --dest \"%s\" --relaunch \"%s\" --args \"%s\"",
			tmp_helper, (unsigned long)GetCurrentProcessId(), g_upd.zip_path, g_upd.hl_root, g_upd.exe_path, args );
	}
	else
	{
		Q_snprintf( cmdline, sizeof( cmdline ),
			"\"%s\" --pid %lu --zip \"%s\" --dest \"%s\" --relaunch \"%s\"",
			tmp_helper, (unsigned long)GetCurrentProcessId(), g_upd.zip_path, g_upd.hl_root, g_upd.exe_path );
	}

	memset( &si, 0, sizeof( si ));
	si.cb = sizeof( si );
	memset( &pi, 0, sizeof( pi ));

	if( !CreateProcessA( tmp_helper, cmdline, NULL, NULL, FALSE, 0, NULL, g_upd.hl_root, &si, &pi ))
	{
		CL_UpdaterSetState( RT_UPD_ERROR, "Failed to launch rt_updater.exe." );
		return;
	}

	CloseHandle( pi.hThread );
	CloseHandle( pi.hProcess );
	Sys_Quit( "rt_updater" );
}

static void CL_UpdaterCheckNow_f( void )
{
	CL_UpdaterStartCheck( true );
}

static void CL_UpdaterApply_f( void )
{
	if( g_upd.dl_handle || g_upd.pending_verify )
		return;

	if( !g_upd.asset_url[0] || !CL_UpdaterIsValidHex64( g_upd.expected_sha256 ))
	{
		CL_UpdaterSetState( RT_UPD_ERROR, "No verified update ready to download." );
		return;
	}

	Cvar_FullSet( "rt_update_progress", "0", FCVAR_READ_ONLY );
	CL_UpdaterSetState( RT_UPD_DOWNLOADING, va( "Downloading %s...", g_upd.latest_tag ));

	g_upd.dl_handle = HTTP_DownloadToPath( g_upd.asset_url, g_upd.part_path, CL_UpdaterOnProgress, CL_UpdaterOnDownloadDone, NULL );
	if( !g_upd.dl_handle )
		CL_UpdaterSetState( RT_UPD_ERROR, "Failed to start download." );
}

static void CL_UpdaterCancel_f( void )
{
	if( g_upd.dl_handle )
	{
		HTTP_CancelDownload( g_upd.dl_handle );
		g_upd.dl_handle = NULL;
	}
	DeleteFileA( g_upd.part_path );
	Cvar_FullSet( "rt_update_progress", "0", FCVAR_READ_ONLY );
	CL_UpdaterSetState( RT_UPD_IDLE, "" );
}

static void CL_UpdaterSkip_f( void )
{
	if( g_upd.latest_tag[0] )
		Cvar_Set( "rt_update_skip", g_upd.latest_tag );
}

static void CL_UpdaterResolvePaths( void )
{
	char bin_dir[MAX_SYSPATH];
	char *slash;

	GetModuleFileNameA( NULL, g_upd.exe_path, sizeof( g_upd.exe_path ));
	Q_strncpy( bin_dir, g_upd.exe_path, sizeof( bin_dir ));

	slash = strrchr( bin_dir, '\\' );
	if( slash )
		*slash = '\0';

	slash = strrchr( bin_dir, '\\' );
	if( slash && !Q_stricmp( slash + 1, "rt_bin" ))
		*slash = '\0';

	Q_strncpy( g_upd.hl_root, bin_dir, sizeof( g_upd.hl_root ));
	Q_snprintf( g_upd.part_path, sizeof( g_upd.part_path ), "%s\\rt_update.zip.part", g_upd.hl_root );
	Q_snprintf( g_upd.zip_path, sizeof( g_upd.zip_path ), "%s\\rt_update.zip", g_upd.hl_root );
	Q_snprintf( g_upd.notes_path, sizeof( g_upd.notes_path ), "%s\\rt_updated_notes.txt", g_upd.hl_root );
}

void CL_UpdaterInit( void )
{
	if( Host_IsDedicated() || g_upd.inited )
		return;

	memset( &g_upd, 0, sizeof( g_upd ));
	CL_UpdaterResolvePaths();

	Cvar_RegisterVariable( &rt_update_check );
	Cvar_RegisterVariable( &rt_update_skip );
	Cvar_RegisterVariable( &rt_update_last_version );
	Cvar_RegisterVariable( &rt_update_state );
	Cvar_RegisterVariable( &rt_update_progress );
	Cvar_RegisterVariable( &rt_update_version );
	Cvar_RegisterVariable( &rt_update_url );
	Cvar_RegisterVariable( &rt_update_current );
	Cvar_RegisterVariable( &rt_update_message );

	Cmd_AddCommand( "rt_update_check_now", CL_UpdaterCheckNow_f, "check GitHub for latest stable release" );
	Cmd_AddCommand( "rt_update_apply", CL_UpdaterApply_f, "download and apply available update" );
	Cmd_AddCommand( "rt_update_cancel", CL_UpdaterCancel_f, "cancel active update download" );
	Cmd_AddCommand( "rt_update_skip_current", CL_UpdaterSkip_f, "skip notifications for latest release tag" );

	g_upd.inited = true;
}

void CL_UpdaterFrame( void )
{
	if( !g_upd.inited )
		return;

	if( g_upd.pending_verify )
	{
		g_upd.pending_verify = false;

		if( !CL_UpdaterVerifyFileSha256( g_upd.part_path, g_upd.expected_sha256 ))
		{
			DeleteFileA( g_upd.part_path );
			Cvar_FullSet( "rt_update_progress", "0", FCVAR_READ_ONLY );
			CL_UpdaterSetState( RT_UPD_ERROR, "SHA-256 verification failed." );
			return;
		}

		CL_UpdaterLaunchHelper();
		return;
	}

	if( !g_upd.checked_notes && host.realtime > 1.5 )
	{
		FILE *nfp;
		g_upd.checked_notes = true;

		nfp = fopen( g_upd.notes_path, "rb" );
		if( nfp )
		{
			char url[512];
			size_t n = fread( url, 1, sizeof( url ) - 1, nfp );
			fclose( nfp );
			DeleteFileA( g_upd.notes_path );
			url[n] = '\0';
			while( n > 0 && ( url[n - 1] == '\r' || url[n - 1] == '\n' || url[n - 1] == ' ' ))
				url[--n] = '\0';

			if( Q_strnicmp( url, RT_UPDATE_URL_PREFIX, Q_strlen( RT_UPDATE_URL_PREFIX )))
				Q_strncpy( url, RT_UPDATE_RELEASES_URL, sizeof( url ));

			Cvar_FullSet( "rt_update_url", url, FCVAR_READ_ONLY );
			Cvar_DirectSet( &rt_update_last_version, XASH_RT_VERSION );
			Host_WriteConfig();
			g_upd.auto_checked = true;
			Cbuf_AddText( "menu_updatenotesdialog\n" );
			return;
		}

		if( !rt_update_last_version.string[0] )
		{
			Cvar_DirectSet( &rt_update_last_version, XASH_RT_VERSION );
			Host_WriteConfig();
		}
		else
		{
			rt_semver_t prev_ver, cur_ver;
			if( CL_UpdaterParseSemver( rt_update_last_version.string, &prev_ver ) &&
				CL_UpdaterParseSemver( XASH_RT_VERSION, &cur_ver ) &&
				CL_UpdaterCompareSemver( &cur_ver, &prev_ver ) > 0 )
			{
				const char *url = RT_UPDATE_RELEASES_URL;
				if( !Q_strstr( XASH_RT_VERSION, "-g" ))
					url = va( "https://github.com/boofiboi/xash-rt/releases/tag/%s", XASH_RT_VERSION );
				Cvar_FullSet( "rt_update_url", url, FCVAR_READ_ONLY );
				Cvar_DirectSet( &rt_update_last_version, XASH_RT_VERSION );
				Host_WriteConfig();
				g_upd.auto_checked = true;
				Cbuf_AddText( "menu_updatenotesdialog\n" );
				return;
			}
			else if( Q_strcmp( rt_update_last_version.string, XASH_RT_VERSION ))
			{
				Cvar_DirectSet( &rt_update_last_version, XASH_RT_VERSION );
				Host_WriteConfig();
			}
		}
	}

	if( !g_upd.auto_checked && rt_update_check.value != 0 && host.realtime > 1.5 )
	{
		g_upd.auto_checked = true;
		CL_UpdaterStartCheck( false );
	}
}

void CL_UpdaterShutdown( void )
{
	if( !g_upd.inited )
		return;

	if( g_upd.dl_handle )
	{
		HTTP_CancelDownload( g_upd.dl_handle );
		g_upd.dl_handle = NULL;
	}

	g_upd.inited = false;
}

#endif
