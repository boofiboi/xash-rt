#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include "miniz.h"
#include "miniz.c"

static void show_error( const wchar_t *fmt, ... )
{
	wchar_t buf[2048];
	va_list args;

	va_start( args, fmt );
	_vsnwprintf_s( buf, _countof( buf ), _TRUNCATE, fmt, args );
	va_end( args );

	MessageBoxW( NULL, buf, L"Xash-RT Updater", MB_OK | MB_ICONERROR );
}

static int is_safe_rel_path( const char *name )
{
	const char *p = name;

	if( !name || !name[0] )
		return 0;

	if( name[0] == '/' || name[0] == '\\' )
		return 0;

	if( strchr( name, ':' ))
		return 0;

	while( *p )
	{
		if( p[0] == '.' && p[1] == '.' && ( p[2] == '/' || p[2] == '\\' || p[2] == '\0' ))
			return 0;

		while( *p && *p != '/' && *p != '\\' )
			p++;

		while( *p == '/' || *p == '\\' )
			p++;
	}

	return 1;
}

static int make_parent_dirs( const wchar_t *full_path )
{
	wchar_t tmp[MAX_PATH * 2];
	wchar_t *p;

	wcscpy_s( tmp, _countof( tmp ), full_path );

	for( p = tmp; *p; p++ )
	{
		if( *p == L'/' )
			*p = L'\\';
	}

	for( p = tmp; *p; p++ )
	{
		if( *p == L'\\' )
		{
			if( p > tmp && *( p - 1 ) == L':' )
				continue;

			*p = L'\0';
			if( tmp[0] && !CreateDirectoryW( tmp, NULL ))
			{
				DWORD err = GetLastError();
				if( err != ERROR_ALREADY_EXISTS )
					return 0;
			}
			*p = L'\\';
		}
	}

	return 1;
}

static size_t zip_write_cb( void *opaque, mz_uint64 file_ofs, const void *buf, size_t n )
{
	FILE *fp = (FILE *)opaque;
	(void)file_ofs;
	return fwrite( buf, 1, n, fp );
}

static int utf8_to_wide( const char *src, wchar_t *dst, int dst_count )
{
	return MultiByteToWideChar( CP_UTF8, 0, src, -1, dst, dst_count ) > 0;
}

static int wide_to_utf8( const wchar_t *src, char *dst, int dst_size )
{
	return WideCharToMultiByte( CP_UTF8, 0, src, -1, dst, dst_size, NULL, NULL ) > 0;
}

static int extract_entry_with_retry( mz_zip_archive *zip, mz_uint index, const wchar_t *out_path )
{
	int attempt;

	for( attempt = 0; attempt < 20; attempt++ )
	{
		FILE *fp = _wfopen( out_path, L"wb" );
		if( fp )
		{
			mz_bool ok = mz_zip_reader_extract_to_callback( zip, index, zip_write_cb, fp, 0 );
			fclose( fp );
			return ok ? 1 : 0;
		}
		Sleep( 150 );
	}

	return 0;
}

int WINAPI WinMain( HINSTANCE hInst, HINSTANCE hPrev, LPSTR lpCmdLine, int nCmdShow )
{
	int argc = 0;
	LPWSTR *argv;
	DWORD parent_pid = 0;
	const wchar_t *zip_w = NULL;
	const wchar_t *dest_w = NULL;
	const wchar_t *relaunch_w = NULL;
	const wchar_t *args_w = NULL;
	char zip_utf8[MAX_PATH * 4];
	mz_zip_archive zip;
	mz_uint count, i;

	(void)hInst;
	(void)hPrev;
	(void)lpCmdLine;
	(void)nCmdShow;

	argv = CommandLineToArgvW( GetCommandLineW(), &argc );
	if( !argv )
	{
		show_error( L"Failed to parse command line." );
		return 1;
	}

	for( i = 1; (int)i < argc; i++ )
	{
		if( wcscmp( argv[i], L"--pid" ) == 0 && (int)i + 1 < argc )
			parent_pid = (DWORD)_wtoi( argv[++i] );
		else if( wcscmp( argv[i], L"--zip" ) == 0 && (int)i + 1 < argc )
			zip_w = argv[++i];
		else if( wcscmp( argv[i], L"--dest" ) == 0 && (int)i + 1 < argc )
			dest_w = argv[++i];
		else if( wcscmp( argv[i], L"--relaunch" ) == 0 && (int)i + 1 < argc )
			relaunch_w = argv[++i];
		else if( wcscmp( argv[i], L"--args" ) == 0 && (int)i + 1 < argc )
			args_w = argv[++i];
	}

	if( !zip_w || !dest_w )
	{
		show_error( L"Missing required updater arguments." );
		LocalFree( argv );
		return 1;
	}

	if( parent_pid != 0 )
	{
		HANDLE proc = OpenProcess( SYNCHRONIZE, FALSE, parent_pid );
		if( proc )
		{
			WaitForSingleObject( proc, 30000 );
			CloseHandle( proc );
		}
		Sleep( 250 );
	}

	if( !wide_to_utf8( zip_w, zip_utf8, sizeof( zip_utf8 )))
	{
		show_error( L"Invalid zip path encoding." );
		LocalFree( argv );
		return 1;
	}

	memset( &zip, 0, sizeof( zip ));
	if( !mz_zip_reader_init_file( &zip, zip_utf8, 0 ))
	{
		show_error( L"Failed to open update archive:\n%s", zip_w );
		LocalFree( argv );
		return 1;
	}

	count = mz_zip_reader_get_num_files( &zip );
	for( i = 0; i < count; i++ )
	{
		mz_zip_archive_file_stat st;
		wchar_t rel_w[MAX_PATH * 2];
		wchar_t out_w[MAX_PATH * 2];
		wchar_t *p;

		if( !mz_zip_reader_file_stat( &zip, i, &st ))
		{
			mz_zip_reader_end( &zip );
			show_error( L"Failed to read archive entry %u.", i );
			LocalFree( argv );
			return 1;
		}

		if( !is_safe_rel_path( st.m_filename ))
		{
			mz_zip_reader_end( &zip );
			show_error( L"Refused unsafe path inside update archive." );
			LocalFree( argv );
			return 1;
		}

		if( !utf8_to_wide( st.m_filename, rel_w, _countof( rel_w )))
		{
			mz_zip_reader_end( &zip );
			show_error( L"Failed to convert archive path." );
			LocalFree( argv );
			return 1;
		}

		for( p = rel_w; *p; p++ )
		{
			if( *p == L'/' )
				*p = L'\\';
		}

		_snwprintf_s( out_w, _countof( out_w ), _TRUNCATE, L"%s\\%s", dest_w, rel_w );

		if( mz_zip_reader_is_file_a_directory( &zip, i ))
		{
			CreateDirectoryW( out_w, NULL );
			continue;
		}

		if( !make_parent_dirs( out_w ))
		{
			mz_zip_reader_end( &zip );
			show_error( L"Failed to create directory for:\n%s", out_w );
			LocalFree( argv );
			return 1;
		}

		if( !extract_entry_with_retry( &zip, i, out_w ))
		{
			mz_zip_reader_end( &zip );
			show_error( L"Failed to extract file:\n%s", out_w );
			LocalFree( argv );
			return 1;
		}
	}

	mz_zip_reader_end( &zip );
	DeleteFileW( zip_w );

	if( relaunch_w && relaunch_w[0] )
	{
		wchar_t cmd[4096];
		STARTUPINFOW si;
		PROCESS_INFORMATION pi;

		if( args_w && args_w[0] )
			_snwprintf_s( cmd, _countof( cmd ), _TRUNCATE, L"\"%s\" %s", relaunch_w, args_w );
		else
			_snwprintf_s( cmd, _countof( cmd ), _TRUNCATE, L"\"%s\"", relaunch_w );

		memset( &si, 0, sizeof( si ));
		si.cb = sizeof( si );
		memset( &pi, 0, sizeof( pi ));

		if( CreateProcessW( relaunch_w, cmd, NULL, NULL, FALSE, 0, NULL, dest_w, &si, &pi ))
		{
			CloseHandle( pi.hThread );
			CloseHandle( pi.hProcess );
		}
	}

	LocalFree( argv );
	return 0;
}
