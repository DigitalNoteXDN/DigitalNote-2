#include "compat.h"
#ifndef WIN32
// v2.0.0.9 W-10: FD_SETSIZE, for the -maxconnections clamp.  POSIX guarantees it
// in <sys/select.h>; compat.h defines it for WIN32 but on POSIX only gets it
// transitively.  Stated explicitly rather than relied on.
#include <sys/select.h>
#endif

#include <boost/interprocess/sync/file_lock.hpp>
#include <boost/thread.hpp>
#include <boost/lexical_cast.hpp>

#ifndef WIN32
#include <signal.h>
#endif

#include "ssliostreamdevice.h"
#include "cclientuiinterface.h"
#include "eccverifyhandle.h"
#include "util.h"
#include "types/ccriticalsection.h"
#include "thread.h"
#include "main_extern.h"
#include "ctxmempool.h"
#include "rpcserver.h"
#include "smsg.h"
#include "cdbenv.h"
#include "net.h"
#include "main.h"
#include "masternodeman.h"
#include "cwallet.h"
#include "cblocklocator.h"
#include "ckey.h"
#include "ui_translate.h"
#include "main_const.h"
#include "checkpoints.h"
#include "chainparams.h"
#include "cmasternodeconfig.h"
#include "cmasternodeconfigentry.h"
#include "masternodeconfig.h"
#include "netbase.h"
#include "wallet.h"
#include "version.h"
#include "masternode_extern.h"
#include "cmasternodeman.h"
#include "cmasternodepayments.h"
#include "spork.h"
#include "cblock.h"
#include "cblockindex.h"
#include "txdb-leveldb.h"
#include "ckeyid.h"
#include "cnodestination.h"
#include "cscriptid.h"
#include "cstealthaddress.h"
#include "net/caddrdb.h"
#include "caddrman.h"
#include "cmasternodedb.h"
#include "mnengine_extern.h"
#include "cmnenginesigner.h"
#include "cactivemasternode.h"
#include "cmnenginepool.h"
#include "mnengine.h"
#include "ckeymetadata.h"
#include "cstealthkeymetadata.h"
#include "cmasterkey.h"
#include "cwallettx.h"
#include "ctxout.h"
#include "caccountingentry.h"
#include "webwallet.h"

#include "init.h"

#ifdef ENABLE_WALLET
#include "db.h"
#include "walletdb.h"
#include "walletrebuild.h"
#endif

#ifdef ENABLE_WALLET
CWallet* pwalletMain = NULL;
int nWalletBackups = 10;
int nNewHeight;
#endif
CClientUIInterface uiInterface;
bool fConfChange;
unsigned int nNodeLifespan;
unsigned int nDerivationMethodIndex;
unsigned int nMinerSleep;
bool fUseFastIndex;
bool fOnlyTor = false;
bool fWalletLoadComplete = false;


//////////////////////////////////////////////////////////////////////////////
//
// Shutdown
//

//
// Thread management and startup/shutdown:
//
// The network-processing threads are all part of a thread group
// created by AppInit() or the Qt main() function.
//
// A clean exit happens when StartShutdown() or the SIGTERM
// signal handler sets fRequestShutdown, which triggers
// the DetectShutdownThread(), which interrupts the main thread group.
// DetectShutdownThread() then exits, which causes AppInit() to
// continue (it .joins the shutdown thread).
// Shutdown() is then
// called to clean up database connections, and stop other
// threads that should only be stopped after the main network-processing
// threads have exited.
//
// Note that if running -daemon the parent process returns from AppInit2
// before adding any threads to the threadGroup, so .join_all() returns
// immediately and the parent exits from main().
//
// Shutdown for Qt is very similar, only it uses a QTimer to detect
// fRequestShutdown getting set, and then does the normal Qt
// shutdown thing.
//

volatile bool fRequestShutdown = false;

void StartShutdown()
{
	fRequestShutdown = true;
}

bool ShutdownRequested()
{
	return fRequestShutdown;
}

static boost::scoped_ptr<ECCVerifyHandle> globalVerifyHandle;

void Shutdown()
{
	fRequestShutdown = true; // Needed when we shutdown the wallet

	LogPrintf("Shutdown : In progress...\n");

	static CCriticalSection cs_Shutdown;

	TRY_LOCK(cs_Shutdown, lockShutdown);

	if (!lockShutdown)
	{
		return;
	}

	RenameThread("DigitalNote-shutoff");

	mempool.AddTransactionsUpdated(1);

	StopRPCThreads();

	DigitalNote::SMSG::Shutdown();
	DigitalNote::Webwallet::Shutdown();

#ifdef ENABLE_WALLET
	ShutdownRPCMining();

	if (pwalletMain)
	{
		bitdb.Flush(false);
	}
	
#endif
	StopNode();

	UnregisterNodeSignals(GetNodeSignals());
	DumpMasternodes();

	{
		LOCK(cs_main);
#ifdef ENABLE_WALLET
		if (pwalletMain)
		{
			pwalletMain->SetBestChain(CBlockLocator(pindexBest));
		}
#endif
	}

#ifdef ENABLE_WALLET
	if (pwalletMain)
	{
		bitdb.Flush(true);
	}
#endif

	boost::filesystem::remove(GetPidFile());
	UnregisterAllWallets();

#ifdef ENABLE_WALLET
	delete pwalletMain;
	pwalletMain = NULL;
#endif

	globalVerifyHandle.reset();
	ECC_Stop();
	
	LogPrintf("Shutdown : done\n");
}

//
// Signal handlers are very limited in what they are allowed to do, so:
//
void HandleSIGTERM(int)
{
	fRequestShutdown = true;
}

void HandleSIGHUP(int)
{
	fReopenDebugLog = true;
}

bool static InitError(const std::string &str)
{
	uiInterface.ThreadSafeMessageBox(str, "", CClientUIInterface::MSG_ERROR);

	return false;
}

bool static InitWarning(const std::string &str)
{
	uiInterface.ThreadSafeMessageBox(str, "", CClientUIInterface::MSG_WARNING);
	
	return true;
}

bool static Bind(const CService &addr, bool fError = true)
{
	if (IsLimited(addr))
	{
		return false;
	}

	std::string strError;

	if (!BindListenPort(addr, strError))
	{
		if (fError)
		{
			return InitError(strError);
		}
		
		return false;
	}
	
	return true;
}

// Core-specific options shared between UI and daemon
std::string HelpMessage()
{
	std::string strUsage = ui_translate("Options:") + "\n";

	strUsage += "  -?                     " + ui_translate("This help message") + "\n";
	strUsage += "  -conf=<file>           " + ui_translate("Specify configuration file (default: DigitalNote.conf). A relative path is resolved inside the network data directory (e.g. testnet/); an absolute path is used as-is") + "\n";
	strUsage += "  -pid=<file>            " + ui_translate("Specify pid file (default: DigitalNoted.pid)") + "\n";
	strUsage += "  -datadir=<dir>         " + ui_translate("Specify data directory") + "\n";
	strUsage += "  -wallet=<dir>          " + ui_translate("Specify wallet file (within data directory)") + "\n";
	strUsage += "  -dbcache=<n>           " + ui_translate("Set database cache size in megabytes (default: 100)") + "\n";
	strUsage += "  -dblogsize=<n>         " + ui_translate("Set database disk log size in megabytes (default: 100)") + "\n";
	strUsage += "  -timeout=<n>           " + ui_translate("Specify connection timeout in milliseconds (default: 5000)") + "\n";
	strUsage += "  -proxy=<ip:port>       " + ui_translate("Connect through SOCKS5 proxy") + "\n";
	strUsage += "  -tor=<ip:port>         " + ui_translate("Use proxy to reach tor hidden services (default: same as -proxy)") + "\n";
	strUsage += "  -dns                   " + ui_translate("Allow DNS lookups for -addnode, -seednode and -connect") + "\n";
	strUsage += "  -port=<port>           " + ui_translate("Listen for connections on <port> (default: 18092, testnet: 28092)") + "\n";
	strUsage += "  -maxconnections=<n>    " + ui_translate("Maintain at most <n> connections to peers (default: 125)") + "\n";
	strUsage += "  -addnode=<ip>          " + ui_translate("Add a node to connect to and attempt to keep the connection open") + "\n";
	strUsage += "  -connect=<ip>          " + ui_translate("Connect only to the specified node(s)") + "\n";
	strUsage += "  -seednode=<ip>         " + ui_translate("Connect to a node to retrieve peer addresses, and disconnect") + "\n";
	strUsage += "  -externalip=<ip>       " + ui_translate("Specify your own public address") + "\n";
	strUsage += "  -onlynet=<net>         " + ui_translate("Only connect to nodes in network <net> (IPv4, IPv6 or Tor)") + "\n";
	strUsage += "  -discover              " + ui_translate("Discover own IP address (default: 1 when listening and no -externalip)") + "\n";
	strUsage += "  -listen                " + ui_translate("Accept connections from outside (default: 1 if no -proxy or -connect)") + "\n";
	strUsage += "  -bind=<addr>           " + ui_translate("Bind to given address. Use [host]:port notation for IPv6") + "\n";
	strUsage += "  -dnsseed               " + ui_translate("Query for peer addresses via DNS lookup, if low on addresses (default: 1 unless -connect)") + "\n";
	strUsage += "  -forcednsseed          " + ui_translate("Always query for peer addresses via DNS lookup (default: 0)") + "\n";
	strUsage += "  -synctime              " + ui_translate("Sync time with other nodes. Disable if time on your system is precise e.g. syncing with NTP (default: 1)") + "\n";
	strUsage += "  -banscore=<n>          " + ui_translate("Threshold for disconnecting misbehaving peers (default: 100)") + "\n";
	strUsage += "  -bantime=<n>           " + ui_translate("Number of seconds to keep misbehaving peers from reconnecting (default: 86400)") + "\n";
	strUsage += "  -maxreceivebuffer=<n>  " + ui_translate("Maximum per-connection receive buffer, <n>*1000 bytes (default: 5000)") + "\n";
	strUsage += "  -maxsendbuffer=<n>     " + ui_translate("Maximum per-connection send buffer, <n>*1000 bytes (default: 1000)") + "\n";

#ifdef USE_UPNP
	#if USE_UPNP
		strUsage += "  -upnp                  " + ui_translate("Use UPnP to map the listening port (default: 1 when listening)") + "\n";
	#else
		strUsage += "  -upnp                  " + ui_translate("Use UPnP to map the listening port (default: 0)") + "\n";
	#endif
#endif

	strUsage += "  -paytxfee=<amt>        " + ui_translate("Fee per KB to add to transactions you send") + "\n";
	strUsage += "  -mininput=<amt>        " + ui_translate("Ignore wallet outputs below this value for staking and when recognising incoming transactions; incoming payments below it are not recorded. Does not affect sending (default: 0)") + "\n";

	if (fHaveGUI)
	{
		strUsage += "  -server                " + ui_translate("Accept command line and JSON-RPC commands") + "\n";
	}
	
#if !defined(WIN32)
	if (!fHaveGUI)	// v2.0.0.9 rc12: DigitalNoted's option (DigitalNote-qt ignores it)
	{
		strUsage += "  -daemon                " + ui_translate("Run in the background as a daemon and accept commands") + "\n";
	}
#endif

	strUsage += "  -testnet               " + ui_translate("Use the test network. Must be given on the command line: testnet= in a configuration file does NOT select the network") + "\n";
	strUsage += "  -debug=<category>      " + ui_translate("Output debugging information (default: 0, supplying <category> is optional)") + "\n";
	strUsage +=                               ui_translate("If <category> is not supplied, output all debugging information.") + "\n";
	strUsage +=                               ui_translate("Equivalent ways to enable all categories: -debug, -debug=all, -debug=1") + "\n";
	strUsage +=                               ui_translate("Disable: -debug=0 or -nodebug") + "\n";
	strUsage +=                               ui_translate("<category> can be:");
	strUsage +=                                 " addrman, alert, db, lock, rand, rpc, selectcoins, mempool, net,"; // Don't translate these and qt below
	strUsage +=                                 " coinage, coinstake, creation, stakemodifier,";
	strUsage +=                                 " masternode, mnengine, instantx, smsg, webwallet, retarget, init, checkblock, MINEOUT";

	if (fHaveGUI)
	{
		strUsage += ", qt.\n";
	}
	else
	{
		strUsage += ".\n";
	}

	strUsage += "  -logtimestamps         " + ui_translate("Prepend debug output with timestamp") + "\n";
	strUsage += "  -shrinkdebugfile       " + ui_translate("Shrink debug.log file on client startup (default: 1 when no -debug)") + "\n";
	strUsage += "  -printtoconsole        " + ui_translate("Send trace/debug info to console instead of debug.log file") + "\n";
	strUsage += "  -regtest               " + ui_translate("Enter regression test mode, which uses a special chain in which blocks can be "
												"solved instantly. This is intended for regression testing tools and app development.") + "\n";
	strUsage += "  -rpcuser=<user>        " + ui_translate("Username for JSON-RPC connections") + "\n";
	strUsage += "  -rpcpassword=<pw>      " + ui_translate("Password for JSON-RPC connections") + "\n";
	strUsage += "  -rpcport=<port>        " + ui_translate("Listen for JSON-RPC connections on <port> (default: 18094, testnet: 28094)") + "\n";
	strUsage += "  -rpcallowip=<ip>       " + ui_translate("Allow JSON-RPC connections from specified IP address") + "\n";

	if (!fHaveGUI)
	{
		strUsage += "  -rpcconnect=<ip>       " + ui_translate("Send commands to node running on <ip> (default: 127.0.0.1)") + "\n";
		strUsage += "  -rpcwait               " + ui_translate("Wait for RPC server to start") + "\n";
	}
	
	strUsage += "  -rpcthreads=<n>        " + ui_translate("Set the number of threads to service RPC calls (default: 4)") + "\n";
	strUsage += "  -blocknotify=<cmd>     " + ui_translate("Execute command when the best block changes (%s in cmd is replaced by block hash)") + "\n";
	strUsage += "  -walletnotify=<cmd>    " + ui_translate("Execute command when a wallet transaction changes (%s in cmd is replaced by TxID)") + "\n";
	strUsage += "  -confchange            " + ui_translate("Count unconfirmed change as pending, not available, until it has a confirmation; it cannot be spent before then either way (default: 1)") + "\n";
	strUsage += "  -alertnotify=<cmd>     " + ui_translate("Execute command when a relevant alert is received (%s in cmd is replaced by message)") + "\n";
	strUsage += "  -upgradewallet         " + ui_translate("Upgrade wallet to latest format") + "\n";
	strUsage += "  -createwalletbackups=<n> " + ui_translate("Number of automatic wallet backups (default: 10)") + "\n";
	strUsage += "  -keypool=<n>           " + ui_translate("Set key pool size to <n> (default: 1000) (litemode: 100)") + "\n";
	strUsage += "  -rescan                " + ui_translate("Rescan the block chain for missing wallet transactions") + "\n";
	strUsage += "  -rebuildwallet         " + ui_translate("Dump and recreate wallet.dat to reclaim free pages and rebuild structure. Safe; the original wallet is preserved as wallet.dat.bak.") + "\n";
	strUsage += "  -salvagewallet         " + ui_translate("DEPRECATED -- see -rebuildwallet (Tools menu: Compact Wallet)") + "\n";
	strUsage += "  -checkblocks=<n>       " + ui_translate("How many blocks to check at startup (default: 500, 0 = all)") + "\n";
	strUsage += "  -checklevel=<n>        " + ui_translate("How thorough the block verification is (0-7, default: 1)") + "\n";
	strUsage += "  -loadblock=<file>      " + ui_translate("Imports blocks from external blk000?.dat file") + "\n";
	strUsage += "  -maxorphanblocks=<n>   " + strprintf(ui_translate("Keep at most <n> unconnectable blocks in memory (default: %u)"), DEFAULT_MAX_ORPHAN_BLOCKS) + "\n";
	strUsage += "  -backtoblock=<n>       " + ui_translate("Rollback local block chain to block height <n> (command line only; mainnet: not below the last checkpoint, 1000000)") + "\n";
	strUsage += "  -maxblockheight=<n>    " + ui_translate("Stop sync when block height reaches <n>") + "\n";

	strUsage += "\n" + ui_translate("Block creation options:") + "\n";
	strUsage += "  -blockminsize=<n>      "   + ui_translate("Set minimum block size in bytes (default: 0)") + "\n";
	strUsage += "  -blockmaxsize=<n>      "   + strprintf(ui_translate("Set maximum block size in bytes (default and maximum: %u)"), MIN_BLOCK_SIZE/2) + "\n";	// v2.0.0.9 rc12: capped in CreateNewBlock
	strUsage += "  -blockprioritysize=<n> "   + ui_translate("Set maximum size of high-priority/low-fee transactions in bytes (default: 50000)") + "\n";

	strUsage += "\n" + ui_translate("SSL options: (see the DigitalNote Wiki for SSL setup instructions)") + "\n";
	strUsage += "  -rpcssl                                  " + ui_translate("Use OpenSSL (https) for JSON-RPC connections") + "\n";
	strUsage += "  -rpcsslcertificatechainfile=<file.cert>  " + ui_translate("Server certificate file (default: server.cert)") + "\n";
	strUsage += "  -rpcsslprivatekeyfile=<file.pem>         " + ui_translate("Server private key (default: server.pem)") + "\n";
	strUsage += "  -rpcsslciphers=<ciphers>                 " + ui_translate("Acceptable ciphers (default: TLSv1.2+HIGH:TLSv1+HIGH:!SSLv3:!SSLv2:!aNULL:!eNULL:!3DES:@STRENGTH)") + "\n";
	strUsage += "  -litemode=<n>          " + ui_translate("Disable all MasterNode related functionality (0-1, default: 0)") + "\n";
	strUsage += "\n" + ui_translate("Masternode options:") + "\n";
	strUsage += "  -masternode=<n>            " + ui_translate("Enable the client to act as a masternode (0-1, default: 0)") + "\n";
	strUsage += "  -mnconf=<file>             " + ui_translate("Specify masternode configuration file (default: masternode.conf)") + "\n";
	strUsage += "  -mnconflock=<n>            " + ui_translate("Lock masternodes from masternode configuration file (default: 1)") + "\n";
	strUsage += "  -masternodeprivkey=<n>     " + ui_translate("Set the masternode private key") + "\n";
	strUsage += "  -masternodeaddr=<n>        " + ui_translate("Set external address:port to get to this masternode (example: address:port)") + "\n";
	strUsage += "  -masternodeminprotocol=<n> " + strprintf(ui_translate("Ignore masternodes less than version (default: %d)"), MIN_POOL_PEER_PROTO_VERSION) + "\n";
	strUsage += "  -masternodepaymentskey=<key> " + ui_translate("Spork-signing private key (network operators only). Loaded at startup; startup fails if the key is invalid") + "\n";

	strUsage += "\n" + ui_translate("InstantX options:") + "\n";
	strUsage += "  -enableinstantx=<n>    " + ui_translate("Enable instantx, show confirmations for locked transactions (bool, default: true)") + "\n";
	strUsage += "  -instantxdepth=<n>     " + strprintf(ui_translate("Show N confirmations for a successfully locked transaction (0-60, default: %u)"), nInstantXDepth) + "\n";
	strUsage += ui_translate("Secure messaging options:") + "\n" +
		"  -nosmsg                                  " + ui_translate("Disable secure messaging.") + "\n" +
		"  -debugsmsg                               " + ui_translate("Log extra debug messages.") + "\n" +
		"  -smsgscanchain                           " + ui_translate("Scan the block chain for public key addresses on startup.") + "\n";
	strUsage += "  -stakethreshold=<n> " + ui_translate("This will set the output size of your stakes to never be below this number (default: 1000)") + "\n";
	strUsage += "  -liveforktoggle=<n> " + ui_translate("No effect (retained for compatibility; a non-zero value below the current block height still stops startup)") + "\n";
	strUsage += "  -webwallet=<0|1> " + ui_translate("Start an UNAUTHENTICATED WebSocket push server on all IPv4 interfaces, port 7778, that sends secure-message (SMSG) contents to any client, and switch to web-wallet account mapping (default: 0)") + "\n";

	return strUsage;
}

/** Sanity checks
 *  Ensure that DigitalNote is running in a usable environment with all
 *  necessary library support.
 */
bool InitSanityCheck(void)
{
	if(!ECC_InitSanityCheck())
	{
		InitError("OpenSSL appears to lack support for elliptic curve cryptography. For more "
				  "information, visit https://en.bitcoin.it/wiki/OpenSSL_and_EC_Libraries");
				  
		return false;
	}

	// TODO: remaining sanity checks, see #4081

	return true;
}

/** Initialize bitcoin.
 *  @pre Parameters should be parsed and config file should be read.
 */
bool AppInit2(boost::thread_group& threadGroup)
{
	// ********************************************************* Step 1: setup
#ifdef _MSC_VER
	// Turn off Microsoft heap dump noise
	_CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE);
	_CrtSetReportFile(_CRT_WARN, CreateFileA("NUL", GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, 0));
#endif

#if _MSC_VER >= 1400
	// Disable confusing "helpful" text message on abort, Ctrl-C
	_set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif

#ifdef WIN32
	// Enable Data Execution Prevention (DEP)
	// Minimum supported OS versions: WinXP SP3, WinVista >= SP1, Win Server 2008
	// A failure is non-critical and needs no further attention!
	#ifndef PROCESS_DEP_ENABLE
		// We define this here, because GCCs winbase.h limits this to _WIN32_WINNT >= 0x0601 (Windows 7),
		// which is not correct. Can be removed, when GCCs winbase.h is fixed!
		#define PROCESS_DEP_ENABLE 0x00000001
	#endif

	typedef BOOL (WINAPI *PSETPROCDEPPOL)(DWORD);

	PSETPROCDEPPOL setProcDEPPol = (PSETPROCDEPPOL)GetProcAddress(GetModuleHandleA("Kernel32.dll"), "SetProcessDEPPolicy");
	
	if (setProcDEPPol != NULL)
	{
		setProcDEPPol(PROCESS_DEP_ENABLE);
	}
#endif

#ifndef WIN32
	umask(077);

	// Clean shutdown on SIGTERM
	struct sigaction sa;
	sa.sa_handler = HandleSIGTERM;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);

	// Reopen debug.log on SIGHUP
	struct sigaction sa_hup;
	sa_hup.sa_handler = HandleSIGHUP;
	sigemptyset(&sa_hup.sa_mask);
	sa_hup.sa_flags = 0;
	sigaction(SIGHUP, &sa_hup, NULL);
#endif

	// ********************************************************* Step 2: parameter interactions

	nNodeLifespan = GetArg("-addrlifespan", 7);
	fUseFastIndex = GetBoolArg("-fastindex", true);
	nMinerSleep = GetArg("-minersleep", 500);

	nDerivationMethodIndex = 0;

	if (!SelectParamsFromCommandLine())
	{
		return InitError("Invalid combination of -testnet and -regtest.");
	}

	// v2.0.0.9 rc12: ReadConfigFile ignores testnet= / regtest= lines (the network
	// comes from the command line only, so the call above repeats the startup choice).
	if (fConfNetworkLineIgnored)
	{
		InitWarning(ui_translate("Warning: testnet= / regtest= in the configuration file is ignored. Start with -testnet (or -regtest) to use that network."));
	}

	if (TestNet())
	{
		SoftSetBoolArg("-irc", true);
	}

	if (mapArgs.count("-bind"))
	{
		// when specifying an explicit binding address, you want to listen on it
		// even when -connect or -proxy is specified
		if (SoftSetBoolArg("-listen", true))
		{
			LogPrintf("AppInit2 : parameter interaction: -bind set -> setting -listen=1\n");
		}
	}

	// v2.0.0.9 W-10: -maxconnections, read HERE and clamped.
	//
	// nMaxConnections used to be initialised by GetArg() at FILE SCOPE in
	// net.cpp -- a static initialiser that ran before mapArgs existed, so the
	// option was silently ignored and every node ran at 125.  It is now set
	// here, after parameters are parsed.
	//
	// >>> THE CLAMP IS NOT OPTIONAL. <<<  The peer loop uses select(), which
	// cannot address a descriptor >= FD_SETSIZE; doing so writes past the end
	// of an fd_set on the stack.  While the option was ignored that could not
	// happen.  The moment it is honoured, an operator setting it high enough
	// gets memory corruption rather than an error -- so fixing the static-init
	// bug and adding this clamp MUST land together.
	//
	// Descriptors are allocated lowest-first, so reserving
	// MIN_CORE_FILEDESCRIPTORS for everything that is not a peer socket, plus
	// one per listen socket and MAX_ADDNODE_CONNECTIONS for the separate addnode
	// budget (W-11), keeps every peer socket below FD_SETSIZE.  Same arithmetic
	// Bitcoin Core uses.
	//
	// Not ported: Bitcoin's RaiseFileDescriptorLimit().  Exceeding the process
	// rlimit makes socket()/accept() fail cleanly with EMFILE, which is a
	// refused connection, not corruption -- and the default of 125 is far below
	// any realistic rlimit.
	{
		int nBind = std::max((int)mapMultiArgs["-bind"].size(), 1);
		int nUserMaxConnections = std::max((int)GetArg("-maxconnections", DEFAULT_MAX_PEER_CONNECTIONS), 0);
		int nFDLimit = (int)FD_SETSIZE - nBind - MIN_CORE_FILEDESCRIPTORS - MAX_ADDNODE_CONNECTIONS;

		nMaxConnections = std::max(std::min(nUserMaxConnections, nFDLimit), 0);

		if (nMaxConnections < nUserMaxConnections)
		{
			InitWarning(strprintf(ui_translate("Reducing -maxconnections from %d to %d, because of system limitations."),
				nUserMaxConnections, nMaxConnections));
		}

		LogPrintf("AppInit2 : -maxconnections %d (requested %d, FD_SETSIZE %d, %d bind)\n",
			nMaxConnections, nUserMaxConnections, (int)FD_SETSIZE, nBind);
	}

	// Process masternode config
	// v2.0.0.9 rc9 (review 2.#19, A18): the result was ignored, so a malformed
	// line was invisible.  Malformed lines are now skipped individually; warn.
	if (!masternodeConfig.read(GetMasternodeConfigFile()))
	{
		LogPrintf("WARNING: masternode.conf has line(s) that could not be parsed and were "
				  "skipped -- see the 'Could not parse masternode.conf line' entries above\n");
	}

	if (mapArgs.count("-connect") && mapMultiArgs["-connect"].size() > 0)
	{
		// when only connecting to trusted nodes, do not seed via DNS, or listen by default
		if (SoftSetBoolArg("-dnsseed", false))
		{
			LogPrintf("AppInit2 : parameter interaction: -connect set -> setting -dnsseed=0\n");
		}
		
		if (SoftSetBoolArg("-listen", false))
		{
			LogPrintf("AppInit2 : parameter interaction: -connect set -> setting -listen=0\n");
		}
	}

	if (mapArgs.count("-proxy"))
	{
		// to protect privacy, do not listen by default if a default proxy server is specified
		if (SoftSetBoolArg("-listen", false))
		{
			LogPrintf("AppInit2 : parameter interaction: -proxy set -> setting -listen=0\n");
		}
		
		// to protect privacy, do not use UPNP when a proxy is set. The user may still specify -listen=1
		// to listen locally, so don't rely on this happening through -listen below.
		if (SoftSetBoolArg("-upnp", false))
		{
			LogPrintf("AppInit2 : parameter interaction: -proxy set -> setting -upnp=0\n");
		}
		
		// to protect privacy, do not discover addresses by default
		if (SoftSetBoolArg("-discover", false))
		{
			LogPrintf("AppInit2 : parameter interaction: -proxy set -> setting -discover=0\n");
		}
	}

	if (!GetBoolArg("-listen", true))
	{
		// do not map ports or try to retrieve public IP when not listening (pointless)
		if (SoftSetBoolArg("-upnp", false))
		{
			LogPrintf("AppInit2 : parameter interaction: -listen=0 -> setting -upnp=0\n");
		}
		
		if (SoftSetBoolArg("-discover", false))
		{
			LogPrintf("AppInit2 : parameter interaction: -listen=0 -> setting -discover=0\n");
		}
	}

	if (mapArgs.count("-externalip"))
	{
		// if an explicit public IP is specified, do not try to find others
		if (SoftSetBoolArg("-discover", false))
		{
			LogPrintf("AppInit2 : parameter interaction: -externalip set -> setting -discover=0\n");
		}
	}

	if (GetBoolArg("-salvagewallet", false))
	{
		// -salvagewallet is deprecated. The underlying CWalletDB::Recover
		// path has a known silent-data-loss bug: BDB Salvage(aggressive)
		// returns raw pages including ghosts/torn writes, and Recover's
		// inner loop uses DB_NOOVERWRITE -- so any record collision
		// (including good keys colliding with stale dummies from earlier
		// pages) is silently dropped. Replaced by -rebuildwallet which
		// uses BDB-cursor-level dump/restore and preserves all record
		// types (watch-only, A4 locks, stealth, BIP39 mnemonic, address
		// book entries) that -salvagewallet would lose even when it
		// "succeeds".
		//
		// Refuse unless the user has also passed the escape-hatch flag
		// acknowledging the risk. The escape hatch exists for the rare
		// support case where -rebuildwallet itself fails on a wallet so
		// corrupt that only BDB's aggressive page-walk can extract
		// anything.
		if (!GetBoolArg("-iknowsalvagewalletisdangerous", false))
		{
			return InitError(ui_translate(
				"-salvagewallet is deprecated and known to silently drop "
				"records on collision. Use -rebuildwallet instead "
				"(Tools menu: Compact Wallet). To force the legacy "
				"behaviour anyway, additionally pass "
				"-iknowsalvagewalletisdangerous."));
		}
		LogPrintf("WARNING: legacy -salvagewallet path engaged via escape "
		          "hatch. This is known to silently drop records on "
		          "collision. Proceed only if -rebuildwallet has already "
		          "failed and you understand you may lose data.\n");

		// Rewrite just private keys: rescan to find transactions
		if (SoftSetBoolArg("-rescan", true))
		{
			LogPrintf("AppInit2 : parameter interaction: -salvagewallet=1 -> setting -rescan=1\n");
		}
	}

	// ********************************************************* Step 3: parameter-to-internal-flags

	fDebug = !mapMultiArgs["-debug"].empty();

	// Special-case: if -debug=0/-nodebug is set, turn off debugging messages
	const std::vector<std::string>& categories = mapMultiArgs["-debug"];

	if (GetBoolArg("-nodebug", false) || find(categories.begin(), categories.end(), std::string("0")) != categories.end())
	{
		fDebug = false;
	}

	if(fDebug)
	{
		fDebugSmsg = true;
	}
	else
	{
		fDebugSmsg = GetBoolArg("-debugsmsg", false);
	}

	if (fLiteMode)
	{
		fNoSmsg = true;
	}
	else
	{
		fNoSmsg = GetBoolArg("-nosmsg", false);
	}

	// Check for -debugnet (deprecated)
	if (GetBoolArg("-debugnet", false))
	{
		InitWarning(ui_translate("Warning: Deprecated argument -debugnet ignored, use -debug=net"));
	}

	if (fDaemon)
	{
		fServer = true;
	}
	else
	{
		fServer = GetBoolArg("-server", false);
	}
	
	if (!fHaveGUI)
	{
		fServer = true;
	}
	
	fPrintToConsole = GetBoolArg("-printtoconsole", false);
	fLogTimestamps = GetBoolArg("-logtimestamps", true);

#ifdef ENABLE_WALLET
	bool fDisableWallet = GetBoolArg("-disablewallet", false);

	// v2.0.0.9 rc12: the GUI's wallet model needs a wallet.
	if (fDisableWallet && fHaveGUI)
	{
		return InitError(ui_translate("-disablewallet is not supported by DigitalNote-qt. Use DigitalNoted to run a node without a wallet."));
	}

	// v2.0.0.9 rc12: secure messaging needs the wallet (none with -disablewallet).
	if (fDisableWallet && !fNoSmsg)
	{
		fNoSmsg = true;

		LogPrintf("AppInit2 : parameter interaction: -disablewallet set -> secure messaging disabled\n");
	}
#endif

	if (mapArgs.count("-timeout"))
	{
		int nNewTimeout = GetArg("-timeout", 5000);
		
		if (nNewTimeout > 0 && nNewTimeout < 600000)
		{
			nConnectTimeout = nNewTimeout;
		}
	}

#ifdef ENABLE_WALLET
	if (mapArgs.count("-paytxfee"))
	{
		if (!ParseMoney(mapArgs["-paytxfee"], nTransactionFee))
		{
			return InitError(strprintf(ui_translate("Invalid amount for -paytxfee=<amount>: '%s'"), mapArgs["-paytxfee"]));
		}
		
		if (nTransactionFee > 0.25 * COIN)
		{
			InitWarning(ui_translate("Warning: -paytxfee is set very high! This is the transaction fee you will pay if you send a transaction."));
		}
	}	
#endif

	// v2.0.0.9 rc10: default changed from false to true, so the balance is honest.
	//
	// fConfChange only decides whether CWalletTx::IsTrusted() trusts our OWN
	// unconfirmed transactions, i.e. whether unconfirmed change counts as
	// available (false) or pending (true).  It never decided spending: coin
	// selection skips every output with 0 confirmations (CWallet::AvailableCoins,
	// "coincontrol fix / ignore 0 confirm", inherited from TransferCoin), so with
	// the old default the wallet showed change as available that it would refuse
	// to send -- a second send before the next block failed "Insufficient funds"
	// while the balance said there was enough.  Total is unchanged either way.
	//
	// The 0-confirmation filter itself stays: relay policy does not require
	// low-S signatures (script_const.h), so an unconfirmed parent's txid can
	// still be changed by a relaying node, which would strand any child built
	// on its change.
	fConfChange = GetBoolArg("-confchange", true);

#ifdef ENABLE_WALLET
	if (mapArgs.count("-mininput"))
	{
		if (!ParseMoney(mapArgs["-mininput"], nMinimumInputValue))
		{
			return InitError(strprintf(ui_translate("Invalid amount for -mininput=<amount>: '%s'"), mapArgs["-mininput"]));
		}
	}
#endif

	// ********************************************************* Step 4: application initialization: dir lock, daemonize, pidfile, debug log

	// Initialize elliptic curve code
	ECC_Start();

	globalVerifyHandle.reset(new ECCVerifyHandle());

	// Sanity check
	if (!InitSanityCheck())
	{
		return InitError(ui_translate("Initialization sanity check failed. DigitalNote is shutting down."));
	}
	
	std::string strDataDir = GetDataDir().string();
	
#ifdef ENABLE_WALLET
	std::string strWalletFileName = GetArg("-wallet", "wallet.dat");

	// strWalletFileName must be a plain filename without a directory
	if (strWalletFileName != boost::filesystem::path(strWalletFileName).stem().string() + boost::filesystem::path(strWalletFileName).extension().string())
	{
		return InitError(strprintf(ui_translate("Wallet %s resides outside data directory %s."), strWalletFileName, strDataDir));
	}
	
#endif

	// Make sure only a single DigitalNote process is using the data directory.
	boost::filesystem::path pathLockFile = GetDataDir() / ".lock";
	FILE* file = fopen(pathLockFile.string().c_str(), "a"); // empty lock file; created if it doesn't exist.

	if (file)
	{
		fclose(file);
	}

	static boost::interprocess::file_lock lock(pathLockFile.string().c_str());

	if (!lock.try_lock())
	{
		return InitError(strprintf(ui_translate("Cannot obtain a lock on data directory %s. DigitalNote is probably already running."), strDataDir));
	}

	if (GetBoolArg("-shrinkdebugfile", !fDebug))
	{
		ShrinkDebugFile();
	}

	LogPrintf("\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n");
	LogPrintf("DigitalNote version %s (%s)\n", FormatFullVersion(), CLIENT_DATE);
	LogPrintf("Using OpenSSL version %s\n", SSLeay_version(SSLEAY_VERSION));

	if (!fLogTimestamps)
	{
		LogPrintf("Startup time: %s\n", DateTimeStrFormat("%x %H:%M:%S", GetTime()));
	}

	LogPrintf("Default data directory %s\n", GetDefaultDataDir().string());
	LogPrintf("Used data directory %s\n", strDataDir);
	std::ostringstream strErrors;

	if (mapArgs.count("-masternodepaymentskey")) // masternode payments priv key
	{
		// Skip masternodePayments.SetPrivKey() startup check: that system's
		// CheckSignature verifies against CMasternodePayments::strMainPubKey
		// which is "" (never initialised in the codebase), so SetPrivKey
		// returns false unconditionally even when the WIF is perfectly valid.
		// The masternode-payments master infrastructure is non-operational
		// network-wide; payee selection is FindOldestNotInVec before
		// voted-consensus activation and the voted queue after it (v2.0.0.8+).
		// The -masternodepaymentskey arg is used solely to load the
		// spork-signing privkey; the masternodePayments side stays disabled
		// (enabled = false) which matches actual network behaviour.

		if (!sporkManager.SetPrivKey(GetArg("-masternodepaymentskey", "")))
		{
			return InitError(ui_translate("Unable to sign spork message, wrong key?"));
		}
	}

	//ignore masternodes below protocol version
	nMasternodeMinProtocol = GetArg("-masternodeminprotocol", MIN_POOL_PEER_PROTO_VERSION);

	//log startup time for advanced Masternode checks delay (required for proper sync)
	nMasterNodeChecksDelayBaseTime = GetTime();

	if (fDaemon)
	{
		fprintf(stdout, "DigitalNote server starting\n"); 
	}

	int64_t nStart;

	// ********************************************************* Step 5: Backup wallet and verify wallet database integrity
#ifdef ENABLE_WALLET
	if (!fDisableWallet)
	{
		boost::filesystem::path backupDir = GetDataDir() / "backups";
		
		if (!boost::filesystem::exists(backupDir))
		{
			// Always create backup folder to not confuse the operating system's file browser
			boost::filesystem::create_directories(backupDir);
		}
		
		nWalletBackups = GetArg("-createwalletbackups", 10);
		nWalletBackups = std::max(0, std::min(10, nWalletBackups));
		
		if(nWalletBackups > 0)
		{
			std::string sourcePathStr = GetDataDir().string();
			sourcePathStr += "/" + strWalletFileName;
			boost::filesystem::path sourceFile = sourcePathStr;
			
			if (boost::filesystem::exists(backupDir) && boost::filesystem::exists(sourceFile))
			{
				// Create backup of the wallet
				std::string dateTimeStr = DateTimeStrFormat(".%Y-%m-%d-%H.%M", GetTime());
				std::string backupPathStr = backupDir.string();
				
				backupPathStr += "/" + strWalletFileName;
				
				boost::filesystem::path backupFile = backupPathStr + dateTimeStr;
				
				sourceFile.make_preferred();
				backupFile.make_preferred();
				
				try
				{
					LogPrintf("Creating backup of %s -> %s\n", sourceFile, backupFile);
					
					boost::filesystem::copy_file(sourceFile, backupFile);
					
					LogPrintf("Creating backup of %s -> %s\n", sourceFile, backupFile);
				}
				catch(boost::filesystem::filesystem_error &error) {
					LogPrintf("Failed to create backup %s\n", error.what());
				}
				
				// Keep only the last 10 backups, including the new one of course
				typedef std::multimap<std::time_t, boost::filesystem::path> folder_set_t;
				
				folder_set_t folder_set;
				boost::filesystem::directory_iterator end_iter;
				boost::filesystem::path backupFolder = backupDir.string();
				
				backupFolder.make_preferred();
				
				// Build map of backup files for current(!) wallet sorted by last write time
				boost::filesystem::path currentFile;
				
				for (boost::filesystem::directory_iterator dir_iter(backupFolder); dir_iter != end_iter; ++dir_iter)
				{
					// Only check regular files
					if ( boost::filesystem::is_regular_file(dir_iter->status()))
					{
						currentFile = dir_iter->path().filename();
						
						// Only add the backups for the current wallet, e.g. wallet.dat.*
						if(currentFile.string().find(strWalletFileName) != std::string::npos)
						{
							folder_set.insert(folder_set_t::value_type(boost::filesystem::last_write_time(dir_iter->path()), *dir_iter));
						}
					}
				}
				
				// Loop backward through backup files and keep the N newest ones (1 <= N <= 10)
				int counter = 0;
				
				for(std::multimap<std::time_t, boost::filesystem::path>::reverse_iterator file = folder_set.rbegin(); file != folder_set.rend(); file++)
				{
					counter++;
					
					if (counter > nWalletBackups)
					{
						// More than nWalletBackups backups: delete oldest one(s)
						try
						{
							boost::filesystem::remove((*file).second);
							
							LogPrintf("Old backup deleted: %s\n", (*file).second);
						}
						catch(boost::filesystem::filesystem_error &error)
						{
							LogPrintf("Failed to delete backup %s\n", error.what());
						}
					}
				}
			}
		}


		uiInterface.InitMessage(ui_translate("Verifying database integrity..."));

		if (!bitdb.Open(GetDataDir()))
		{
			// try moving the database env out of the way
			boost::filesystem::path pathDatabase = GetDataDir() / "database";
			boost::filesystem::path pathDatabaseBak = GetDataDir() / strprintf("database.%d.bak", GetTime());
			
			try
			{
				boost::filesystem::rename(pathDatabase, pathDatabaseBak);
				
				LogPrintf("Moved old %s to %s. Retrying.\n", pathDatabase.string(), pathDatabaseBak.string());
			}
			catch(boost::filesystem::filesystem_error &error)
			{
				 // failure is ok (well, not really, but it's not worse than what we started with)
			}

			// try again
			if (!bitdb.Open(GetDataDir()))
			{
				// if it still fails, it probably means we can't even create the database env
				std::string msg = strprintf(ui_translate("Error initializing wallet database environment %s!"), strDataDir);
				
				return InitError(msg);
			}
		}

		// Rebuild Wallet handler.
		//
		// Triggered by either -rebuildwallet (CLI flag) OR the GUI-written
		// flag file (.rebuildwallet-pending in datadir). Both paths run
		// the same orchestrator, which dumps the live wallet, validates
		// the dump, builds a fresh BDB, verifies it by cursor walk, and
		// atomically swaps wallet.dat with wallet.dat.bak.
		//
		// On failure during pre-swap, wallet.dat is untouched and the GUI
		// will be told via the .rebuildwallet-result marker file. We then
		// fall through to normal load so the user's wallet is at least
		// usable. On failure during the swap itself, the next-launch
		// recovery path inside RebuildWallet() will complete the swap
		// before pre-flight runs.
		//
		// We consume the pending flag in ALL cases (success and failure)
		// so a broken state can't cause an infinite rebuild loop.
		const bool fRebuildPending = RebuildPendingFlagExists();
		const bool fRebuildArg     = GetBoolArg("-rebuildwallet", false);

		// v2.0.0.9 rc9 (review 1 5.6, A12): an interrupted swap (wallet.dat
		// missing, but .bak and .new both present) must be completed on EVERY
		// start, whatever the pending flag says.  The flag is consumed on the
		// launch that ran the rebuild, so without this a failed second rename
		// fell through to LoadWallet, which created a NEW EMPTY wallet.dat --
		// and from then on recovery never ran.  RebuildWallet's first block
		// completes the swap; if that fails we refuse to start (below).
		const boost::filesystem::path pathWalletLive = GetDataDir() / strWalletFileName;
		const bool fInterruptedSwap =
			!boost::filesystem::exists(pathWalletLive)
			&& boost::filesystem::exists(GetDataDir() / (strWalletFileName + ".bak"))
			&& boost::filesystem::exists(GetDataDir() / (strWalletFileName + ".new"));

		if (fRebuildPending || fRebuildArg || fInterruptedSwap)
		{
			LogPrintf("AppInit2: rebuild requested (pending-flag=%s, arg=%s, interrupted-swap=%s)\n",
			          fRebuildPending ? "yes" : "no",
			          fRebuildArg ? "yes" : "no",
			          fInterruptedSwap ? "yes" : "no");

			uiInterface.InitMessage(ui_translate("Preparing wallet rebuild..."));

			std::string strRebuildErr;
			bool fOK = RebuildWallet(bitdb, strWalletFileName, strRebuildErr);

			// Consume the flag regardless of outcome. The result marker
			// (written by RebuildWallet itself, success or failure) is
			// what the GUI reads for outcome reporting -- we never want
			// to retry the rebuild silently on the next launch.
			RebuildPendingFlagRemove();

			if (!fOK && !boost::filesystem::exists(pathWalletLive)
			    && (boost::filesystem::exists(GetDataDir() / (strWalletFileName + ".bak"))
			        || boost::filesystem::exists(GetDataDir() / (strWalletFileName + ".new"))))
			{
				// v2.0.0.9 rc9 (A12): never continue with no wallet.dat while the
				// user's wallet is sitting in .bak / .new -- LoadWallet would
				// create an empty one and hide it.  (With no wallet and no
				// leftovers at all, e.g. -rebuildwallet on a fresh datadir, we
				// fall through to normal load exactly as before.)
				LogPrintf("AppInit2: RebuildWallet failed and %s is missing: %s\n",
				          pathWalletLive.string(), strRebuildErr);

				return InitError(strprintf(ui_translate(
					"Wallet rebuild could not be completed and %s is missing: %s\n"
					"Your wallet is safe in %s.bak / %s.new in the data directory."
					" Do NOT start the wallet until this is resolved."),
					strWalletFileName, strRebuildErr, strWalletFileName, strWalletFileName));
			}

			if (!fOK)
			{
				LogPrintf("AppInit2: RebuildWallet failed: %s\n",
				          strRebuildErr);
				// Don't InitError out -- the user's original wallet is
				// untouched (RebuildWallet guarantees this in pre-swap
				// failures, and auto-recovers post-swap failures on the
				// next launch). Continue to normal load so the wallet
				// is usable; the GUI will surface the failure on first
				// paint.
			}
			else
			{
				LogPrintf("AppInit2: RebuildWallet succeeded; "
				          "continuing init with the rebuilt wallet.\n");
			}

			// Either way, we want a rescan after rebuild because the
			// wallet's tx cache state should be reconstructed from
			// canonical chain data rather than carried over.
			if (fOK && SoftSetBoolArg("-rescan", true))
			{
				LogPrintf("AppInit2 : parameter interaction: "
				          "-rebuildwallet=1 -> setting -rescan=1\n");
			}
		}

		if (GetBoolArg("-salvagewallet", false))
		{
			// Reachable only if -iknowsalvagewalletisdangerous was also
			// passed -- this path is gated by the deprecation refusal in
			// step 2 (see the comment block there for the full rationale).
			// Recover readable keypairs:
			if (!CWalletDB::Recover(bitdb, strWalletFileName, true))
			{
				return false;
			}
		}

		if (boost::filesystem::exists(GetDataDir() / strWalletFileName))
		{
			// v2.0.0.9 S3.11 (FINDING-2026-001): detect corruption WITHOUT invoking
			// the deprecated CWalletDB::Recover salvage.  The old code passed
			// CWalletDB::Recover as Verify()'s recovery callback, so a normal
			// startup that found BDB corruption silently ran the same
			// Salvage()+DB_NOOVERWRITE path that -salvagewallet was gated off for
			// (it can drop live records with no clear warning).  We now VERIFY
			// ONLY (NULL callback) and, on corruption, route recovery through the
			// safe RebuildWallet() -- the cursor-walk rebuild that keeps only live
			// records and swaps atomically, exactly the path -rebuildwallet uses.
			CDBEnv::VerifyResult r = bitdb.Verify(strWalletFileName, NULL);

			if (r == CDBEnv::RECOVER_FAIL)
			{
				LogPrintf("AppInit2: wallet.dat failed BDB verification; "
				          "auto-recovering via RebuildWallet (safe path).\n");

				uiInterface.InitMessage(ui_translate("Recovering corrupt wallet..."));

				std::string strRebuildErr;
				bool fOK = RebuildWallet(bitdb, strWalletFileName, strRebuildErr);

				if (!fOK)
				{
					LogPrintf("AppInit2: auto RebuildWallet failed: %s\n", strRebuildErr);

					return InitError(strprintf(ui_translate(
						"wallet.dat is corrupt and automatic recovery failed: %s\n"
						"As a last resort you can start with"
						" -salvagewallet -iknowsalvagewalletisdangerous, but that path"
						" can silently drop records -- restore from a backup if you"
						" have one."), strRebuildErr));
				}

				std::string msg = strprintf(ui_translate(
					"Warning: wallet.dat was corrupt and has been rebuilt. The"
					" original was saved as wallet.dat.bak in %s. If your balance or"
					" transactions look wrong, restore from a backup."), strDataDir);
				InitWarning(msg);

				// Reconstruct the wallet's tx cache from canonical chain data.
				if (SoftSetBoolArg("-rescan", true))
				{
					LogPrintf("AppInit2 : parameter interaction: auto-recover"
					          " -> setting -rescan=1\n");
				}
			}
		}
	} // (!fDisableWallet)
#endif // ENABLE_WALLET

	// ********************************************************* Step 6: network initialization

	RegisterNodeSignals(GetNodeSignals());

	// format user agent, check total size
	strSubVersion = FormatSubVersion(
		CLIENT_NAME,
		CLIENT_VERSION,
		mapMultiArgs.count("-uacomment") ? mapMultiArgs["-uacomment"] : std::vector<std::string>()
	);

	if (strSubVersion.size() > MAX_SUBVERSION_LENGTH)
	{
		return InitError(
			strprintf(
				"Total length of network version string %i exceeds maximum of %i characters. Reduce the number and/or size of uacomments.",
				strSubVersion.size(),
				MAX_SUBVERSION_LENGTH
			)
		);
	}

	if (mapArgs.count("-onlynet"))
	{
		std::set<enum Network> nets;
		for(std::string snet : mapMultiArgs["-onlynet"])
		{
			enum Network net = ParseNetwork(snet);
			
			if(net == NET_TOR)
			{
				fOnlyTor = true;
			}
			
			if (net == NET_UNROUTABLE)
			{
				return InitError(strprintf(ui_translate("Unknown network specified in -onlynet: '%s'"), snet));
			}
			
			nets.insert(net);
		}
		
		for (int n = 0; n < NET_MAX; n++)
		{
			enum Network net = (enum Network)n;
			
			if (!nets.count(net))
			{
				SetLimited(net);
			}
		}
	}
	else
	{
		SetReachable(NET_IPV4);
		SetReachable(NET_IPV6);
	}

	CService addrProxy;
	bool fProxy = false;
	
	if (mapArgs.count("-proxy"))
	{
		addrProxy = CService(mapArgs["-proxy"], 9050);
		
		if (!addrProxy.IsValid())
		{
			return InitError(strprintf(ui_translate("Invalid -proxy address: '%s'"), mapArgs["-proxy"]));
		}
		
		if (!IsLimited(NET_IPV4))
		{
			SetProxy(NET_IPV4, addrProxy);
		}
		
		if (!IsLimited(NET_IPV6))
		{
			SetProxy(NET_IPV6, addrProxy);
		}
		
		SetNameProxy(addrProxy);
		fProxy = true;
	}

	// -tor can override normal proxy, -notor disables tor entirely
	if (!(mapArgs.count("-tor") && mapArgs["-tor"] == "0") && (fProxy || mapArgs.count("-tor")))
	{
		CService addrOnion;
		
		if (!mapArgs.count("-tor"))
		{
			addrOnion = addrProxy;
		}
		else
		{
			addrOnion = CService(mapArgs["-tor"], 9050);
		}
		
		if (!addrOnion.IsValid())
		{
			return InitError(strprintf(ui_translate("Invalid -tor address: '%s'"), mapArgs["-tor"]));
		}
		
		SetProxy(NET_TOR, addrOnion);
		SetReachable(NET_TOR);
	}

	// see Step 2: parameter interactions for more information about these
	fNoListen = !GetBoolArg("-listen", true);
	fDiscover = GetBoolArg("-discover", true);
	fNameLookup = GetBoolArg("-dns", true);

	bool fBound = false;
	
	if (!fNoListen)
	{
		std::string strError;
		
		if (mapArgs.count("-bind"))
		{
			for(std::string strBind : mapMultiArgs["-bind"])
			{
				CService addrBind;
				
				if (!Lookup(strBind.c_str(), addrBind, GetListenPort(), false))
				{
					return InitError(strprintf(ui_translate("Cannot resolve -bind address: '%s'"), strBind));
				}
				
				fBound |= Bind(addrBind);
			}
		}
		else
		{
			struct in_addr inaddr_any;
			inaddr_any.s_addr = INADDR_ANY;
			
			if (!IsLimited(NET_IPV6))
			{
				fBound |= Bind(CService(in6addr_any, GetListenPort()), false);
			}
			
			if (!IsLimited(NET_IPV4))
			{
				fBound |= Bind(CService(inaddr_any, GetListenPort()), !fBound);
			}
		}
		
		if (!fBound)
		{
			return InitError(ui_translate("Failed to listen on any port. Use -listen=0 if you want this."));
		}
	}

	if (mapArgs.count("-externalip"))
	{
		for(std::string strAddr : mapMultiArgs["-externalip"])
		{
			CService addrLocal(strAddr, GetListenPort(), fNameLookup);
			
			if (!addrLocal.IsValid())
			{
				return InitError(strprintf(ui_translate("Cannot resolve -externalip address: '%s'"), strAddr));
			}
			
			AddLocal(CService(strAddr, GetListenPort(), fNameLookup), LOCAL_MANUAL);
		}
	}

#ifdef ENABLE_WALLET
	if (mapArgs.count("-reservebalance")) // ppcoin: reserve balance amount
	{
		if (!ParseMoney(mapArgs["-reservebalance"], nReserveBalance))
		{
			InitError(ui_translate("Invalid amount for -reservebalance=<amount>"));
			
			return false;
		}
	}
#endif

	for(std::string strDest : mapMultiArgs["-seednode"])
	{
		AddOneShot(strDest);
	}

	// ********************************************************* Step 7: load blockchain

	maxBlockHeight = GetArg("-maxblockheight", -1);
	uiInterface.InitMessage(ui_translate("Loading block index..."));

	nStart = GetTimeMillis();

	if (!LoadBlockIndex())
	{
		return InitError(ui_translate("Error loading block database"));
	}

	// as LoadBlockIndex can take several minutes, it's possible the user
	// requested to kill bitcoin-qt during the last operation. If so, exit.
	// As the program has not fully started yet, Shutdown() is possibly overkill.
	if (fRequestShutdown)
	{
		LogPrintf("Shutdown requested. Exiting.\n");
		
		return false;
	}

	LogPrintf(" block index %15dms\n", GetTimeMillis() - nStart);

	if (GetBoolArg("-printblockindex", false) || GetBoolArg("-printblocktree", false))
	{
		PrintBlockTree();
		
		return false;
	}

	if (mapArgs.count("-printblock"))
	{
		std::string strMatch = mapArgs["-printblock"];
		int nFound = 0;
		
		for (std::map<uint256, CBlockIndex*>::iterator mi = mapBlockIndex.begin(); mi != mapBlockIndex.end(); ++mi)
		{
			uint256 hash = (*mi).first;
			
			if (strncmp(hash.ToString().c_str(), strMatch.c_str(), strMatch.size()) == 0)
			{
				CBlockIndex* pindex = (*mi).second;
				CBlock block;
				block.ReadFromDisk(pindex);
				block.BuildMerkleTree();
				
				LogPrintf("%s\n", block.ToString());
				
				nFound++;
			}
		}
		
		if (nFound == 0)
		{
			LogPrintf("No blocks matching %s were found\n", strMatch);
		}
		
		return false;
	}

	// v2.0.0.9 rc12: -backtoblock is honoured from the command line only
	if (fConfBacktoblockIgnored)
	{
		InitWarning(ui_translate("Warning: backtoblock= in the configuration file is ignored. A rollback is a one-time action: use -backtoblock=<height> on the command line."));
	}

	if (mapArgs.count("-backtoblock"))
	{
		strRollbackToBlock = GetArg("-backtoblock", "");

		// v2.0.0.9 rc12: a whole number, from the last hardened checkpoint (mainnet;
		// no fork can split below it) or 1 (testnet, no checkpoints), and below the
		// current height.  Anything else stops startup and changes nothing.
		const int nFloor = std::max(1, Checkpoints::GetTotalBlocksEstimate());
		const int nTip = (pindexBest != NULL ? pindexBest->nHeight : 0);

		if (strRollbackToBlock.empty() || strRollbackToBlock.size() > 9 ||
			strRollbackToBlock.find_first_not_of("0123456789") != std::string::npos)
		{
			return InitError(strprintf("-backtoblock must be a block height (a whole number) from %d to %d.", nFloor, nTip - 1));
		}

		nNewHeight = atoi(strRollbackToBlock.c_str());

		if (nNewHeight < nFloor)
		{
			return InitError(strprintf("-backtoblock must be a block height from %d to %d (%d is below the last checkpoint).", nFloor, nTip - 1, nNewHeight));
		}

		if (nNewHeight >= nTip)
		{
			InitWarning(strprintf("-backtoblock=%d is not below the current height %d; nothing was rolled back.", nNewHeight, nTip));

			strRollbackToBlock = "";
		}
		else
		{
			LogPrintf("Rolling blocks back from height %d to %d\n", nTip, nNewHeight);

			if (nTip - nNewHeight > 5000)
			{
				LogPrintf("Rolling back %d blocks can take a long time; a fresh sync or a bootstrap may be faster.\n", nTip - nNewHeight);
			}
		}

		if(!strRollbackToBlock.empty())
		{
			CBlockIndex* pindex = pindexBest;
			
			while (pindex != NULL && pindex->nHeight > nNewHeight)
			{
				std::ostringstream osHeight;
				osHeight << pindex->nHeight;
				std::string strHeight = osHeight.str();
				
				uiInterface.InitMessage(strprintf("Rolling blocks back... %s to %i \n", strHeight, nNewHeight));
				
				pindex = pindex->pprev;
			}

			if (pindex != NULL)
			{
				LogPrintf("Back to block index %d\n", nNewHeight);
				
				CTxDB txdbAddr("rw");
				CBlock block;
				
				block.ReadFromDisk(pindex);
				block.SetBestChain(txdbAddr, pindex);
			}
		}
	}
	
	// ********************************************************* Step 8: load wallet
#ifdef ENABLE_WALLET
	if (fDisableWallet)
	{
		pwalletMain = NULL;
		
		LogPrintf("Wallet disabled!\n");
	}
	else
	{
		uiInterface.InitMessage(ui_translate("Loading wallet..."));

		nStart = GetTimeMillis();
		bool fFirstRun = true;
		pwalletMain = new CWallet(strWalletFileName);
		DBErrors nLoadWalletRet = pwalletMain->LoadWallet(fFirstRun);
		
		if (nLoadWalletRet != DB_LOAD_OK)
		{
			if (nLoadWalletRet == DB_CORRUPT)
			{
				strErrors << ui_translate("Error loading wallet.dat: Wallet corrupted") << "\n";
			}
			else if (nLoadWalletRet == DB_NONCRITICAL_ERROR)
			{
				std::string msg(ui_translate("Warning: error reading wallet.dat! All keys read correctly, but transaction data"
							 " or address book entries might be missing or incorrect."));
				
				InitWarning(msg);
			}
			else if (nLoadWalletRet == DB_TOO_NEW)
			{
				strErrors << ui_translate("Error loading wallet.dat: Wallet requires newer version of DigitalNote") << "\n";
			}
			else if (nLoadWalletRet == DB_NEED_REWRITE)
			{
				strErrors << ui_translate("Wallet needed to be rewritten: restart DigitalNote to complete") << "\n";
				
				LogPrintf("%s", strErrors.str());
				
				return InitError(strErrors.str());
			}
			else
			{
				strErrors << ui_translate("Error loading wallet.dat") << "\n";
			}
		}

		if (GetBoolArg("-upgradewallet", fFirstRun))
		{
			int nMaxVersion = GetArg("-upgradewallet", 0);
			
			if (nMaxVersion == 0) // the -upgradewallet without argument case
			{
				LogPrintf("Performing wallet upgrade to %i\n", FEATURE_LATEST);
				
				nMaxVersion = CLIENT_VERSION;
				
				pwalletMain->SetMinVersion(FEATURE_LATEST); // permanently upgrade the wallet immediately
			}
			else
			{
				LogPrintf("Allowing wallet upgrade up to %i\n", nMaxVersion);
			}
			
			if (nMaxVersion < pwalletMain->GetVersion())
			{
				strErrors << ui_translate("Cannot downgrade wallet") << "\n";
			}
			
			pwalletMain->SetMaxVersion(nMaxVersion);
		}

		if (fFirstRun)
		{
			// Create new keyUser and set as default key
			RandAddSeedPerfmon();

			CPubKey newDefaultKey;
			
			if (pwalletMain->GetKeyFromPool(newDefaultKey))
			{
				pwalletMain->SetDefaultKey(newDefaultKey);
				
				if (!pwalletMain->SetAddressBookName(pwalletMain->vchDefaultKey.GetID(), ""))
				{
					strErrors << ui_translate("Cannot write default address") << "\n";
				}
			}

			pwalletMain->SetBestChain(CBlockLocator(pindexBest));
		}

		LogPrintf("%s", strErrors.str());
		LogPrintf(" wallet      %15dms\n", GetTimeMillis() - nStart);

		RegisterWallet(pwalletMain);

		CBlockIndex *pindexRescan = pindexBest;
		
		if (GetBoolArg("-rescan", false))
		{
			pindexRescan = pindexGenesisBlock;
		}
		else
		{
			CWalletDB walletdb(strWalletFileName);
			CBlockLocator locator;
			
			if (walletdb.ReadBestBlock(locator))
			{
				pindexRescan = locator.GetBlockIndex();
			}
			else
			{
				pindexRescan = pindexGenesisBlock;
			}
		}
		
		if (pindexBest != pindexRescan && pindexBest && pindexRescan && pindexBest->nHeight > pindexRescan->nHeight)
		{
			uiInterface.InitMessage(ui_translate("Rescanning..."));
			LogPrintf("Rescanning last %i blocks (from block %i)...\n", pindexBest->nHeight - pindexRescan->nHeight, pindexRescan->nHeight);
			
			nStart = GetTimeMillis();
			pwalletMain->ScanForWalletTransactions(pindexRescan, true);
			
			LogPrintf(" rescan      %15dms\n", GetTimeMillis() - nStart);
			
			pwalletMain->SetBestChain(CBlockLocator(pindexBest));
			nWalletDBUpdated++;
		}
	} // (!fDisableWallet)
	
#else // ENABLE_WALLET
	LogPrintf("No wallet compiled in!\n");
#endif // !ENABLE_WALLET
	// ********************************************************* Step 9: import blocks

	std::vector<boost::filesystem::path> vImportFiles;
	if (mapArgs.count("-loadblock"))
	{
		for(std::string strFile : mapMultiArgs["-loadblock"])
		{
			vImportFiles.push_back(strFile);
		}
	}

	threadGroup.create_thread(boost::bind(&ThreadImport, vImportFiles));

	// ********************************************************* Step 10: load peers

	uiInterface.InitMessage(ui_translate("Loading addresses..."));

	nStart = GetTimeMillis();

	{
		CAddrDB adb;
		
		if (!adb.Read(addrman))
		{
			LogPrintf("Invalid or missing peers.dat; recreating\n");
		}
	}

	LogPrintf("Loaded %i addresses from peers.dat  %dms\n",
		addrman.size(),
		GetTimeMillis() - nStart
	);

	// ********************************************************* Step 10.5: startup secure messaging

	DigitalNote::SMSG::Start(fNoSmsg, GetBoolArg("-smsgscanchain", false));

	// ********************************************************* Step 10.6: startup web wallet connector

	DigitalNote::Webwallet::Start(GetBoolArg("-webwallet", false));

	// ********************************************************* Step 11: start node

	if (!CheckDiskSpace())
	{
		return false;
	}

	if (!strErrors.str().empty())
	{
		return InitError(strErrors.str());
	}

	// Check toggle switch for experimental feature testing fork
	// (no InitMessage -- this is a microsecond config-flag read, splash noise)

	strLiveForkToggle = GetArg("-liveforktoggle", "");

	LogPrintf("Checking for experimental testing feature fork toggle...\n");

	if(!strLiveForkToggle.empty())
	{
		LogPrintf("Verifying height selection for experimental testing feature fork toggle...\n");
		
		std::istringstream(strLiveForkToggle) >> nLiveForkToggle;
		
		if(nLiveForkToggle == 0)
		{
			LogPrintf("Continuing with fork toggle manually disabled by user...\n");
		}
		else if(nLiveForkToggle < nBestHeight)
		{
			return InitError(ui_translate("Invalid experimental testing feature fork toggle, please select a higher block than currently sync'd height\n"));
		}
		else
		{
			LogPrintf("Continuing with fork toggle set for block: %s | Happy testing!\n", strLiveForkToggle.c_str());
		}
	}
	else
	{
		nLiveForkToggle = 0;
		LogPrintf("No experimental testing feature fork toggle detected... skipping...\n");
	}

	uiInterface.InitMessage(ui_translate("Loading masternode cache..."));

	CMasternodeDB mndb;
	CMasternodeDB::ReadResult readResult = mndb.Read(mnodeman);

	// v2.0.0.9: the cache load bypasses Add(), so the blindness guard's
	// ever-known payee set would otherwise start empty with a full roster --
	// making the node permanently consider itself blind. Seed it here.
	mnodeman.RebuildEverKnownPayees();

	if (readResult == CMasternodeDB::FileError)
	{
		LogPrintf("Missing masternode cache file - mncache.dat, will try to recreate\n");
	}
	else if (readResult != CMasternodeDB::Ok)
	{
		LogPrintf("Error reading mncache.dat: ");
		
		if(readResult == CMasternodeDB::IncorrectFormat)
		{
			LogPrintf("magic is ok but data has invalid format, will try to recreate\n");
		}
		else
		{
			LogPrintf("file format is unknown or invalid, please fix it manually\n");
		}
	}

	// v2.0.0.8 M1: populate chain-derived lastPaidHeight cache.  Reads recent
	// blocks (up to MAX_LASTPAID_SCAN_DEPTH) and records most-recent payment
	// height for each enabled MN.  Replaces the broken-by-design nLastPaid
	// field (PhaseA-current-state.md S1.5) as the input to selection logic.
	//
	// NOT serialized -- always rebuilt from chain at startup so cache and
	// chain can never diverge.  At ~30 MNs and observed block rates this
	// completes in seconds.
	//
	// v2.0.0.8 UAT-4: the function emits its own throttled splash progress
	// messages ("MN cache: N/M") during the walk to prevent the splash's
	// transparent region from going black during longer scans.  No
	// InitMessage needed here -- if we set one, it would just be overwritten
	// by the function's first progress emit anyway.
	mnodeman.PopulateLastPaidHeightCache();


	fMasterNode = GetBoolArg("-masternode", false);
	
	if(fMasterNode)
	{
		LogPrintf("IS MASTER NODE\n");
		
		strMasterNodeAddr = GetArg("-masternodeaddr", "");

		LogPrintf(" addr %s\n", strMasterNodeAddr.c_str());

		if(!strMasterNodeAddr.empty())
		{
			CService addrTest = CService(strMasterNodeAddr, fNameLookup);
			
			if (!addrTest.IsValid())
			{
				return InitError("Invalid -masternodeaddr address: " + strMasterNodeAddr);
			}
		}

		strMasterNodePrivKey = GetArg("-masternodeprivkey", "");
		if(!strMasterNodePrivKey.empty())
		{
			std::string errorMessage;

			CKey key;
			CPubKey pubkey;

			if(!mnEngineSigner.SetKey(strMasterNodePrivKey, errorMessage, key, pubkey))
			{
				return InitError(ui_translate("Invalid masternodeprivkey. Please see documenation."));
			}

			activeMasternode.pubKeyMasternode = pubkey;

		}
		else
		{
			return InitError(ui_translate("You must specify a masternodeprivkey in the configuration. Please see documentation for help."));
		}

		activeMasternode.ManageStatus();
	}

	// v2.0.0.9 rc9 (review 5.2, A8): lock every masternode.conf collateral
	// output by default, so a normal send can never spend a collateral and take
	// a masternode down.  Was default false (while the -help text said 1).
	// -mnconflock=0 turns it off.  Guards: no wallet under -disablewallet;
	// LockCoin needs cs_wallet; a malformed output index is skipped with a log
	// line instead of throwing out of init.
	if (pwalletMain && GetBoolArg("-mnconflock", true))
	{
		LogPrintf("Locking Masternodes:\n");

		LOCK(pwalletMain->cs_wallet);

		for(CMasternodeConfigEntry mne : masternodeConfig.getEntries())
		{
			LogPrintf("  %s %s\n", mne.getTxHash(), mne.getOutputIndex());

			unsigned int nOutputIndex = 0;

			try
			{
				nOutputIndex = boost::lexical_cast<unsigned int>(mne.getOutputIndex());
			}
			catch (const boost::bad_lexical_cast&)
			{
				LogPrintf("  -mnconflock: skipping alias %s, bad output index '%s'\n",
					mne.getAlias(), mne.getOutputIndex());

				continue;
			}

			uint256 mnTxHash;
			mnTxHash.SetHex(mne.getTxHash());

			COutPoint outpoint = COutPoint(mnTxHash, nOutputIndex);
			pwalletMain->LockCoin(outpoint);
		}
	}

	fEnableInstantX = GetBoolArg("-enableinstantx", fEnableInstantX);
	nInstantXDepth = GetArg("-instantxdepth", nInstantXDepth);
	nInstantXDepth = std::min(std::max(nInstantXDepth, 0), 60);

	//lite mode disables all Masternode related functionality
	fLiteMode = GetBoolArg("-litemode", false);
	
	if(fMasterNode && fLiteMode)
	{
		return InitError("You can not start a masternode in litemode");
	}

	LogPrintf("fLiteMode %d\n", fLiteMode);
	LogPrintf("nInstantXDepth %d\n", nInstantXDepth);

	mnEnginePool.InitCollateralAddress();

	threadGroup.create_thread(boost::bind(&ThreadCheckMNenginePool));

	RandAddSeedPerfmon();

	// reindex addresses found in blockchain
	if(GetBoolArg("-reindexaddr", false))
	{
		uiInterface.InitMessage(ui_translate("Rebuilding address index..."));
		
		CBlockIndex *pblockAddrIndex = pindexBest;
		CTxDB txdbAddr("rw");
		
		while(pblockAddrIndex)
		{
			uiInterface.InitMessage(strprintf("Rebuilding address index, block %i", pblockAddrIndex->nHeight));
			
			bool ReadFromDisk(const CBlockIndex* pindex, bool fReadTransactions=true);
			CBlock pblockAddr;
			
			if(pblockAddr.ReadFromDisk(pblockAddrIndex, true))
			{
				pblockAddr.RebuildAddressIndex(txdbAddr);
			}
			
			pblockAddrIndex = pblockAddrIndex->pprev;
		}
	}

	//// debug print
	LogPrintf("mapBlockIndex.size() = %u\n",   mapBlockIndex.size());
	LogPrintf("nBestHeight = %d\n",                   nBestHeight);

#ifdef ENABLE_WALLET
	LogPrintf("setKeyPool.size() = %u\n",      pwalletMain ? pwalletMain->setKeyPool.size() : 0);
	LogPrintf("mapWallet.size() = %u\n",       pwalletMain ? pwalletMain->mapWallet.size() : 0);
	LogPrintf("mapAddressBook.size() = %u\n",  pwalletMain ? pwalletMain->mapAddressBook.size() : 0);
#endif
	
	StartNode(threadGroup);

#ifdef ENABLE_WALLET
	// InitRPCMining is needed here so getwork/getblocktemplate in the GUI debug console works properly.
	InitRPCMining();
#endif

	if (fServer)
	{
		StartRPCThreads();
	}
	
#ifdef ENABLE_WALLET
	// Mine proof-of-stake blocks in the background
	if (!GetBoolArg("-staking", true))
	{
		LogPrintf("Staking disabled\n");
	}
	else if (pwalletMain)
	{
		threadGroup.create_thread(boost::bind(&ThreadStakeMiner, pwalletMain));
	}
#endif

	// ********************************************************* Step 12: finished

	uiInterface.InitMessage(ui_translate("Done loading"));

#ifdef ENABLE_WALLET
	if (pwalletMain)
	{
		// Add wallet transactions that aren't already in a block to mapTransactions
		pwalletMain->ReacceptWalletTransactions();

		// Run a thread to flush wallet periodically
		threadGroup.create_thread(boost::bind(&ThreadFlushWalletDB, boost::ref(pwalletMain->strWalletFile)));

		// Wallet is now fully loaded and ReacceptWalletTransactions has
		// reconciled vfSpent against chain truth. Safe for GUI polls
		// (e.g. the staking-icon timer) to start querying balance.
		// Before this point, balance polls would walk a partially-loaded
		// wallet and cache wrong values in nAvailableCreditCached.
		fWalletLoadComplete = true;
	}
#endif

	// HOTFIX (v2.0.0.8.1 apple-silicon): SMSG worker threads are
	// spawned HERE (after all other AppInit2 initialisation has
	// completed) rather than during SMSG::Start() at Step 10.5.
	// On macOS Apple Silicon (arm64), starting the SMSG worker
	// threads earlier exposed a race: the worker's first call to
	// MilliSleep() (which then used boost::chrono::steady_clock::now();
	// it now uses std::this_thread::sleep_for, see util.cpp)
	// could crash with SIGSEGV while the main thread was still
	// inside AppInit2.  ARM64's weaker memory ordering exposed the
	// race; x86_64 platforms masked it.  Matches the established
	// "wait until init is done before doing work" pattern used by
	// fWalletLoadComplete above for GUI poll guards.
	DigitalNote::SMSG::StartThreads();

	return !fRequestShutdown;
}

