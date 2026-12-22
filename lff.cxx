// Linux version of ff.CXX. Build with g++ -O2 -std=c++17 -pthread lff.cxx -o lff
#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <sys/stat.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <condition_variable>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

using namespace std;

static void Usage( const char * app )
{
    fprintf( stderr,
        "usage: %s [-l] [-a] [-s] [starting path] filespec\n"
        "    -a  show type, permissions, size in bytes and local modification time\n"
        "    -s  single threaded (default is parallel)\n"
        "    -l  loud mode, show directories searched and errors on stderr\n"
        "    Default path is / excluding /mnt, /proc and /sys. Specify / to include them.\n"
        "    Use -- before paths or names that look like options.\n"
        "    Quote wildcards. Matching is case insensitive. Directory links are not followed.\n"
        "    Examples: lff -a ~/pictures '*.jpg'\n"
        "              lff -s -l . 'file?.txt'\n"
        "              lff slothrust.jpg\n", app );
    exit( 1 );
}

static void PrintAttrib( const string & path, const struct stat & st )
{
    mode_t mode = st.st_mode;
    char attr[] = "-rwxrwxrwx";
    if ( S_ISDIR( mode ) )       attr[ 0 ] = 'd';
    else if ( S_ISLNK( mode ) )  attr[ 0 ] = 'l';
    else if ( S_ISCHR( mode ) )  attr[ 0 ] = 'c';
    else if ( S_ISBLK( mode ) )  attr[ 0 ] = 'b';
    else if ( S_ISFIFO( mode ) ) attr[ 0 ] = 'p';
    else if ( S_ISSOCK( mode ) ) attr[ 0 ] = 's';

    for ( int i = 0; i < 9; ++i )
        if ( !( mode & ( 0400 >> i ) ) )
            attr[ i + 1 ] = '-';

    if ( mode & S_ISUID ) attr[ 3 ] = ( mode & S_IXUSR ) ? 's' : 'S';
    if ( mode & S_ISGID ) attr[ 6 ] = ( mode & S_IXGRP ) ? 's' : 'S';
    if ( mode & S_ISVTX ) attr[ 9 ] = ( mode & S_IXOTH ) ? 't' : 'T';

    struct tm local;
    char date[ 64 ] = "?";
    if ( localtime_r( &st.st_mtime, &local ) )
        strftime( date, sizeof( date ), local.tm_hour < 12 ? "%m-%d-%Y %I:%Ma" : "%m-%d-%Y %I:%Mp", &local );

    printf( "%s  %12lld  %s  %s\n", attr, (long long) st.st_size, date, path.c_str() );
}

struct Search
{
    bool showAttributes = false;
    bool loud = false;
    bool defaultRoot = false;
    string spec;
    string root;

    // A directory is scanned once. Only matches needing attributes and entries
    // on filesystems without d_type require a separate metadata lookup.
    void DoScope( const string & path, vector<string> & children )
    {
        if ( loud )
            fprintf( stderr, "Searching %s for %s\n", path.c_str(), spec.c_str() );

        DIR * dir = opendir( path.c_str() );
        if ( !dir )
        {
            if ( loud || path == root )
                perror( path.c_str() );
            if ( path == root )
                failed = true;
            return;
        }

        string prefix = path == "/" ? path : path + '/';
        for ( ;; )
        {
            errno = 0;
            dirent * entry = readdir( dir );
            if ( !entry )
            {
                if ( errno )
                {
                    if ( loud || path == root )
                        perror( path.c_str() );
                    if ( path == root )
                        failed = true;
                }
                break;
            }

            const char * name = entry->d_name;
            if ( !strcmp( name, "." ) || !strcmp( name, ".." ) )
                continue;

            bool match = !fnmatch( spec.c_str(), name, FNM_CASEFOLD );
            bool isDir = entry->d_type == DT_DIR;
            struct stat st;
            if ( entry->d_type == DT_UNKNOWN || ( match && showAttributes ) )
            {
                if ( fstatat( dirfd( dir ), name, &st, AT_SYMLINK_NOFOLLOW ) )
                {
                    if ( loud )
                        perror( ( prefix + name ).c_str() );
                    continue;
                }
                isDir = S_ISDIR( st.st_mode );
            }

            if ( !match && !isDir )
                continue;

            string full = prefix + name;
            if ( match )
            {
                // One stdio call per line keeps parallel output together.
                if ( showAttributes )
                    PrintAttrib( full, st );
                else
                    puts( full.c_str() );
            }

            if ( isDir && !( defaultRoot && ( full == "/mnt" || full == "/proc" || full == "/sys" ) ) )
                children.push_back( move( full ) );
        }
        closedir( dir );
    }

    mutex lock;
    condition_variable ready;
    vector<string> pending;
    unsigned active = 0;
    bool failed = false; // Only the root scan writes this, read after joining.

    void Worker()
    {
        vector<string> children;
        unique_lock<mutex> guard( lock );
        for ( ;; )
        {
            // An empty queue is final only after the last scan finishes.
            ready.wait( guard, [&] { return !pending.empty() || !active; } );
            if ( pending.empty() )
                return;

            string path = move( pending.back() );
            pending.pop_back();
            ++active;
            guard.unlock();

            DoScope( path, children );

            guard.lock();
            --active;
            for ( string & child : children )
                pending.push_back( move( child ) );
            if ( !active && pending.empty() )
                ready.notify_all();
            else if ( children.size() > 1 )
                ready.notify_all();
            else if ( !children.empty() )
                ready.notify_one();
            children.clear();
        }
    }
};

int main( int argc, char ** argv )
{
    Search search;
    bool singleThreaded = false;
    bool options = true;
    vector<string> args;
    for ( int i = 1; i < argc; ++i )
    {
        const char * arg = argv[ i ];
        if ( options && !strcmp( arg, "--" ) )
            options = false;
        else if ( options && ( arg[ 0 ] == '-' ||
                  ( arg[ 0 ] == '/' && arg[ 1 ] && !arg[ 2 ] && strchr( "aAsSlL", arg[ 1 ] ) ) ) )
        {
            if ( !arg[ 1 ] )
                Usage( argv[ 0 ] );
            for ( ++arg; *arg; ++arg )
                switch ( *arg )
                {
                    case 'a': case 'A': search.showAttributes = true; break;
                    case 's': case 'S': singleThreaded = true; break;
                    case 'l': case 'L': search.loud = true; break;
                    default: Usage( argv[ 0 ] );
                }
        }
        else
            args.emplace_back( arg );
    }

    if ( args.empty() || args.size() > 2 || args.back().empty() || args.back().find( '/' ) != string::npos )
        Usage( argv[ 0 ] );

    search.spec = args.back() == "*.*" ? "*" : args.back();
    search.defaultRoot = args.size() == 1;
    const char * start = search.defaultRoot ? "/" : args.front().c_str();
    char * resolved = realpath( start, nullptr );
    if ( !resolved )
    {
        perror( start );
        return 1;
    }
    search.root = resolved;
    free( resolved );

    search.pending.push_back( search.root );
    vector<thread> workers;
    unsigned count = singleThreaded ? 1 : thread::hardware_concurrency();
    try
    {
        for ( unsigned i = 1; i < count; ++i )
            workers.emplace_back( &Search::Worker, &search );
    }
    catch ( const system_error & )
    {
        // If the thread limit is reached, finish with the workers already started.
    }
    search.Worker();
    for ( thread & worker : workers )
        worker.join();
    return search.failed ? 1 : 0;
}
