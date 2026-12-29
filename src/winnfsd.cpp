#include <winsock2.h>
#include <ws2tcpip.h>
#include "Socket.h"
#include "RPCServer.h"
#include "PortmapProg.h"
#include "NFSProg.h"
#include "MountProg.h"
#include "ServerSocket.h"
#include "DatagramSocket.h"
#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <memory>

// Integration builds can coexist with a running NFS server.
#ifndef WINNFSD_TEST_PORT_OFFSET
#define WINNFSD_TEST_PORT_OFFSET 0
#endif
enum
{
    PORTMAP_PORT = 111 + WINNFSD_TEST_PORT_OFFSET,
    MOUNT_PORT = 1058 + WINNFSD_TEST_PORT_OFFSET,
    NFS_PORT = 2049 + WINNFSD_TEST_PORT_OFFSET
};
enum
{
    PROG_PORTMAP = 100000,
    PROG_NFS = 100003,
    PROG_MOUNT = 100005
};

static unsigned int g_nUID, g_nGID;
static bool g_bLogOn;
static CRPCServer g_RPCServer;
static CPortmapProg g_PortmapProg;
static std::unique_ptr<CNFSProg> g_NFSProg;
static CMountProg g_MountProg;

static void printUsage(char *pExe)
{
    printf("\n");
    printf("Usage: %s [-id <uid> <gid>] [-log on | off] [-pathFile <file>] [-addr <ip>] [export path] [alias path]\n\n", pExe);
    printf("At least one valid directory export is needed\n");
    printf("For example:\n");
    printf("On Windows> %s d:\\work\n", pExe);
    printf("On Linux> mount -t nfs 192.168.12.34:/d/work mount\n\n");
    printf("For another example:\n");
    printf("On Windows> %s d:\\work /exports\n", pExe);
    printf("On Linux> mount -t nfs 192.168.12.34:/exports\n\n");
    printf("Another example where WinNFSd is only bound to a specific interface:\n");
    printf("On Windows> %s -addr 192.168.12.34 d:\\work /exports\n", pExe);
    printf("On Linux> mount -t nfs 192.168.12.34:/exports mount\n\n");
    printf("Use \".\" to export the current directory (works also for -pathFile):\n");
    printf("On Windows> %s . /exports\n", pExe);
}

static void printLine(void)
{
    printf("=====================================================\n");
}

static void printAbout(void)
{
    printLine();
    printf("WinNFSd {{VERSION}} [{{HASH}}]\n");
    printf("Network File System server for Windows\n");
    printf("Copyright (C) 2005 Ming-Yang Kao\n");
    printf("Edited in 2011 by ZeWaren\n");
    printf("Edited in 2013 by Alexander Schneider (Jankowfsky AG)\n");
	printf("Edited in 2014 2015 by Yann Schepens\n");
	printf("Edited in 2016 by Peter Philipp (Cando Image GmbH), Marc Harding\n");
    printLine();
}

static void printHelp(void)
{
    printLine();
    printf("Commands:\n");
    printf("about: display messages about this program\n");
    printf("help: display help\n");
    printf("log on/off: display log messages or not\n");
    printf("list: list mounted clients\n");
    printf("refresh: refresh the mounted folders\n");
    printf("reset: reset NFS request and directory cache state, keeping mounts and file handles\n");
    printf("quit: quit this program\n");
    printLine();
}

static void printCount(void)
{
    int nNum;

    nNum = g_MountProg.GetMountNumber();

    if (nNum == 0) {
        printf("There is no client mounted.\n");
    } else if (nNum == 1) {
        printf("There is 1 client mounted.\n");
    } else {
        printf("There are %d clients mounted.\n", nNum);
    }
}

static void printList(void)
{
    int i, nNum;

    printLine();
    nNum = g_MountProg.GetMountNumber();

    for (i = 0; i < nNum; i++) {
        char *address = g_MountProg.GetClientAddr(i);
        if (address) printf("%s\n", address);
    }

    printCount();
    printLine();
}

static void printConfirmQuit(void)
{
    printf("\n");
    printCount();
    printf("Are you sure to quit? (y/N): ");
}

static void resetNfs()
{
    auto next = std::make_unique<CNFSProg>();
    next->SetUserID(g_nUID, g_nGID);
    next->SetLogOn(g_bLogOn);
    // Set waits for in-flight RPCs. Retire the old handler only after the swap.
    g_RPCServer.Set(PROG_NFS, next.get());
    g_NFSProg = std::move(next);
}

static void inputCommand(void)
{
	char command[20];

	printf("Type 'help' to see help\n\n");

	while (true) {
		if (!fgets(command, sizeof(command), stdin)) return;

		size_t length = strlen(command);
		if (length > 0 && command[length - 1] == '\n') {
			command[length - 1] = '\0';
		}

		if (_stricmp(command, "about") == 0) {
			printAbout();
		} else if (_stricmp(command, "help") == 0) {
			printHelp();
		} else if (_stricmp(command, "log on") == 0 || _stricmp(command, "log off") == 0) {
            g_bLogOn = _stricmp(command, "log on") == 0;
            g_RPCServer.SetLogOn(g_bLogOn);
		} else if (_stricmp(command, "list") == 0) {
			printList();
		} else if (_stricmp(command, "quit") == 0) {
			if (g_MountProg.GetMountNumber() == 0) {
				break;
			} else {
				printConfirmQuit();
				if (!fgets(command, sizeof(command), stdin)) return;

				if (command[0] == 'y' || command[0] == 'Y') {
					break;
				}
			}
		} else if (_stricmp(command, "refresh") == 0) {
			g_MountProg.Refresh();
		} else if (_stricmp(command, "reset") == 0) {
            resetNfs();
            puts("NFS service reset");
            fflush(stdout);
		} else if (strcmp(command, "") != 0) {
			printf("Unknown command: '%s'\n", command);
			printf("Type 'help' to see help\n");
		}
	}
}

static bool start(const char *address)
{
    // Both socket destructors close their listeners on partial startup and on quit.
    struct Daemon {
        const char *name;
        int port, maxClients;
        CServerSocket tcp;
        CDatagramSocket udp;
    } daemons[] = {
        {"Portmap", PORTMAP_PORT, 3},
        {"NFS", NFS_PORT, 10},
        {"Mount", MOUNT_PORT, 3}
    };

    g_PortmapProg.Set(PROG_PORTMAP, 2, PORTMAP_PORT);
    g_PortmapProg.Set(PROG_NFS, 3, NFS_PORT);
    g_PortmapProg.Set(PROG_MOUNT, 1, MOUNT_PORT);
    g_PortmapProg.Set(PROG_MOUNT, 3, MOUNT_PORT);

	g_RPCServer.Set(PROG_PORTMAP, &g_PortmapProg);  //program for portmap
    resetNfs();
	g_RPCServer.Set(PROG_MOUNT, &g_MountProg);  //program for mount
	g_RPCServer.SetLogOn(g_bLogOn);

    for (auto &daemon : daemons) {
        daemon.tcp.SetListener(&g_RPCServer);
        daemon.udp.SetListener(&g_RPCServer);
        if (!daemon.tcp.Open(daemon.port, daemon.maxClients)) {
            fprintf(stderr, "%s daemon failed to open TCP port %d.\n", daemon.name, daemon.port);
            return false;
        }
        if (!daemon.udp.Open(daemon.port)) {
            fprintf(stderr, "%s daemon failed to open UDP port %d.\n", daemon.name, daemon.port);
            return false;
        }
        printf("%s daemon started\n", daemon.name);
    }

    printf("Listening on %s\n", address);
    inputCommand();
    return true;
}

static int missingValue(const char *option)
{
    fprintf(stderr, "Missing argument for %s.\n", option);
    return 1;
}

static bool parseId(const char *value, unsigned int &id)
{
    if (*value < '0' || *value > '9') return false;
    char *end;
    errno = 0;
    const unsigned long number = strtoul(value, &end, 10);
    if (*end || errno == ERANGE) return false;
    id = static_cast<unsigned int>(number);
    return true;
}

int main(int argc, char *argv[])
{
    const char *path = nullptr, *alias = nullptr;
    const char *address = "0.0.0.0";
    bool hasExports = false;

    WSADATA wsaData;

    printAbout();

    if (argc < 2) {
        char *separator = strrchr(argv[0], '\\');
        printUsage(separator ? separator + 1 : argv[0]);
        return 1;
    }

    g_nUID = g_nGID = 0;
    g_bLogOn = true;

    for (int i = 1; i < argc; i++) {//parse parameters
        if (_stricmp(argv[i], "-id") == 0) {
            if (argc - i < 3) return missingValue(argv[i]);
            if (!parseId(argv[i + 1], g_nUID) || !parseId(argv[i + 2], g_nGID)) {
                fprintf(stderr, "Invalid -id: expected two unsigned 32-bit decimal IDs.\n");
                return 1;
            }
            i += 2;
        } else if (_stricmp(argv[i], "-log") == 0) {
            if (argc - i < 2) return missingValue(argv[i]);
            const char *value = argv[++i];
            if (_stricmp(value, "on") && _stricmp(value, "off")) {
                fprintf(stderr, "Invalid -log: expected on or off.\n");
                return 1;
            }
            g_bLogOn = _stricmp(value, "on") == 0;
        } else if (_stricmp(argv[i], "-addr") == 0) {
            if (argc - i < 2) return missingValue(argv[i]);
            address = argv[++i];
            IN_ADDR parsed = {};
            if (InetPtonA(AF_INET, address, &parsed) != 1 || parsed.s_addr == INADDR_NONE) {
                fprintf(stderr, "Invalid -addr: expected an IPv4 address.\n");
                return 1;
            }
            g_listenAddress = parsed.s_addr;
        } else if (_stricmp(argv[i], "-pathFile") == 0) {
            if (argc - i < 2) return missingValue(argv[i]);
            const char *file = argv[++i];
            if (!g_MountProg.SetPathFile(file)) {
                fprintf(stderr, "Can't open -pathFile %s.\n", file);
                return 1;
            }
            if (g_MountProg.Refresh()) hasExports = true;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "Unknown option: %s.\n", argv[i]);
            return 1;
        } else if (argc - i > 2) {
            fprintf(stderr, "Too many arguments: expected an export path and optional alias.\n");
            return 1;
        } else {
            path = argv[i];
            if (i + 1 < argc) alias = argv[i + 1];
            break;
        }
    }

    if (path) {
        if (!g_MountProg.Export(path, alias)) {
            fprintf(stderr, "Invalid export: %s (alias %s).\n", path, alias ? alias : "default");
            return 1;
        }
        hasExports = true;
    }
    if (!hasExports) {
        fprintf(stderr, "No valid exports. Specify a directory or a populated -pathFile.\n");
        return 1;
    }

    HWND console = GetConsoleWindow();

    if (g_bLogOn == false && IsWindow(console)) {
        ShowWindow(console, SW_HIDE); // hides the window
    }

    const int error = WSAStartup(MAKEWORD(1, 1), &wsaData);
    if (error != 0) {
        fprintf(stderr, "WSAStartup failed with error %d.\n", error);
        return 1;
    }
    const bool started = start(address);
    WSACleanup();

    return started ? 0 : 1;
}
