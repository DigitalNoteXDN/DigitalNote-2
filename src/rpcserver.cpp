#include "acceptedconnection.h"
#include <chrono>
#include <boost/algorithm/string/trim.hpp>
#include <boost/filesystem.hpp>
#include <boost/thread.hpp>
#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>

#include "json/json_spirit_reader_template.h"
#include "json/json_spirit_utils.h"
#include "json/json_spirit_writer_template.h"

#include "types/iocontext.h"
#include "crpctable.h"
#include "tinyformat.h"
#include "rpcprotocol.h"
#include "enums/rpcerrorcode.h"
#include "main_const.h"
#include "util.h"
#include "uint/uint256.h"
#include "init.h"
#include "enums/httpstatuscode.h"
#include "ssliostreamdevice.h"
#include "cchainparams.h"
#include "chainparams.h"
#include "ui_translate.h"
#include "ui_interface.h"
#include "base58.h"
#include "boost_ioservices.h"
#include "boost_placeholders.h"
#include "jsonrequest.h"
#include "main_extern.h"

#ifdef ENABLE_WALLET
#include "cwallet.h"
#endif

#include "rpcserver.h"

// v2.0.0.9 (Boost 1.89): boost::asio::deadline_timer was removed from boost/asio.hpp.
// Migrated to steady_timer (chrono-based). Timeout semantics are identical; the only
// change is posix_time::seconds -> std::chrono::seconds at the expires call below.
typedef boost::shared_ptr<boost::asio::steady_timer> share_ptr_deadline_timer_t;
typedef std::map<std::string, share_ptr_deadline_timer_t> map_deadline_timer_t;
 
// RETROCOMPATIBILITY SHOULD NOT BE AN OPTION

static std::string strRPCUserColonPass;

// These are created by StartRPCThreads, destroyed in StopRPCThreads
static ioContext* rpc_io_service = NULL;
static map_deadline_timer_t deadlineTimers;
static boost::asio::ssl::context* rpc_ssl_context = NULL;
static boost::thread_group* rpc_worker_group = NULL;

const CRPCTable tableRPC;

void RPCTypeCheck(const json_spirit::Array& params, const std::list<json_spirit::Value_type>& typesExpected, bool fAllowNull)
{
	unsigned int i = 0;
	for(json_spirit::Value_type t : typesExpected)
	{
		if (params.size() <= i)
		{
			break;
		}
		
		const json_spirit::Value& v = params[i];
		if (!((v.type() == t) || (fAllowNull && (v.type() == json_spirit::null_type))))
		{
			std::string err = strprintf(
				"Expected type %s, got %s",
				json_spirit::Value_type_name[t],
				json_spirit::Value_type_name[v.type()]
			);
			
			throw JSONRPCError(RPC_TYPE_ERROR, err);
		}
		
		i++;
	}
}

void RPCTypeCheck(const json_spirit::Object& o, const std::map<std::string, json_spirit::Value_type>& typesExpected, bool fAllowNull)
{
	for(const std::pair<std::string, json_spirit::Value_type>& t : typesExpected)
	{
		const json_spirit::Value& v = find_value(o, t.first);
		if (!fAllowNull && v.type() == json_spirit::null_type)
		{
			throw JSONRPCError(RPC_TYPE_ERROR, strprintf("Missing %s", t.first));
		}
		
		if (!((v.type() == t.second) || (fAllowNull && (v.type() == json_spirit::null_type))))
		{
			std::string err = strprintf(
				"Expected type %s for %s, got %s",
				json_spirit::Value_type_name[t.second],
				t.first,
				json_spirit::Value_type_name[v.type()]
			);
			
			throw JSONRPCError(RPC_TYPE_ERROR, err);
		}
	}
}

int64_t AmountFromValue(const json_spirit::Value& value)
{
	double dAmount = value.get_real();
	if (dAmount <= 0.0 || dAmount > MAX_SINGLE_TX)
	{
		throw JSONRPCError(RPC_TYPE_ERROR, "Invalid amount");
	}

	CAmount nAmount = roundint64(dAmount * COIN);
	if (!MoneyRange(nAmount))
	{
		throw JSONRPCError(RPC_TYPE_ERROR, "Invalid amount");
	}

	return nAmount;
}

json_spirit::Value ValueFromAmount(int64_t amount)
{
	return (double)amount / (double)COIN;
}

//
// Utilities: convert hex-encoded json_spirit::Values
// (throws error if not hex).
//
uint256 ParseHashV(const json_spirit::Value& v, const std::string &strName)
{
	std::string strHex;
	if (v.type() == json_spirit::str_type)
	{
		strHex = v.get_str();
	}

	if (!IsHex(strHex)) // Note: IsHex("") is false
	{
		throw JSONRPCError(RPC_INVALID_PARAMETER, strName+" must be hexadecimal string (not '"+strHex+"')");
	}

	uint256 result;
	result.SetHex(strHex);

	return result;
}

uint256 ParseHashO(const json_spirit::Object& o, const std::string &strKey)
{
	return ParseHashV(find_value(o, strKey), strKey);
}

std::vector<unsigned char> ParseHexV(const json_spirit::Value& v, const std::string &strName)
{
	std::string strHex;
	if (v.type() == json_spirit::str_type)
	{
		strHex = v.get_str();
	}

	if (!IsHex(strHex))
	{
		throw JSONRPCError(RPC_INVALID_PARAMETER, strName+" must be hexadecimal string (not '"+strHex+"')");
	}

	return ParseHex(strHex);
}

std::vector<unsigned char> ParseHexO(const json_spirit::Object& o, const std::string &strKey)
{
	return ParseHexV(find_value(o, strKey), strKey);
}

json_spirit::Value help(const json_spirit::Array& params, bool fHelp)
{
	if (fHelp || params.size() > 1)
	{
		throw std::runtime_error(
			"help [command]\n"
			"List commands, or get help for a command."
		);
	}

	std::string strCommand;
	if (params.size() > 0)
	{
		strCommand = params[0].get_str();
	}

	return tableRPC.help(strCommand);
}

json_spirit::Value stop(const json_spirit::Array& params, bool fHelp)
{
	// Accept the deprecated and ignored 'detach' boolean argument
	if (fHelp || params.size() > 1)
	{
		throw std::runtime_error(
			"stop\n"
			"Stop DigitalNote server."
		);
	}

	// Shutdown will take long enough that the response should get back
	StartShutdown();

	return "DigitalNote server stopping";
}

bool HTTPAuthorized(std::map<std::string, std::string>& mapHeaders)
{
	std::string strAuth = mapHeaders["authorization"];

	if (strAuth.substr(0,6) != "Basic ")
	{
		return false;
	}

	std::string strUserPass64 = strAuth.substr(6); boost::trim(strUserPass64);
	std::string strUserPass = DecodeBase64(strUserPass64);

	return TimingResistantEqual(strUserPass, strRPCUserColonPass);
}

void ErrorReply(std::ostream& stream, const json_spirit::Object& objError, const json_spirit::Value& id)
{
	// Send error reply from json-rpc error object
	int nStatus = HTTP_INTERNAL_SERVER_ERROR;
	int code = find_value(objError, "code").get_int();

	if (code == RPC_INVALID_REQUEST)
	{
		nStatus = HTTP_BAD_REQUEST;
	}
	else if (code == RPC_METHOD_NOT_FOUND)
	{
		nStatus = HTTP_NOT_FOUND;
	}

	std::string strReply = JSONRPCReply(json_spirit::Value::null, objError, id);

	stream << HTTPReply(nStatus, strReply, false) << std::flush;
}

bool ClientAllowed(const boost::asio::ip::address& address)
{
	// Make sure that IPv4-mapped IPv6 addresses are treated as IPv4 addresses.
	// v2.0.0.9 (Boost 1.87 asio): address_v6::is_v4_compatible() and to_v4() were removed.
	// IPv4-COMPATIBLE addresses (::/96) are an obsolete class deprecated by RFC 4291 (2006)
	// and are no longer accepted here (Boost removed the accessor because the concept is
	// dead); IPv4-MAPPED addresses (::ffff:0:0/96) remain handled, via make_address_v4().
	// For an access-control allow-list this is the conservative direction (it stops giving
	// an obsolete address class special IPv4 treatment). [REVIEW: intentional behaviour change]
	if (address.is_v6() && address.to_v6().is_v4_mapped())
	{
		return ClientAllowed(boost::asio::ip::make_address_v4(boost::asio::ip::v4_mapped, address.to_v6()));
	}

	if (address == boost::asio::ip::address_v4::loopback() ||
		address == boost::asio::ip::address_v6::loopback() ||
		(
			address.is_v4() &&
			// Check whether IPv4 addresses match 127.0.0.0/8 (loopback subnet)
			(address.to_v4().to_uint() & 0xff000000) == 0x7f000000
		)
	)
	{
		return true;
	}

	const std::string strAddress = address.to_string();
	const std::vector<std::string>& vAllow = mapMultiArgs["-rpcallowip"];

	for(std::string strAllow : vAllow)
	{
		if (WildcardMatch(strAddress, strAllow))
		{
			return true;
		}
	}

	return false;
}

// v2.0.0.9 rc12: live RPC connections, for the request read timeout and for StopRPCThreads.
// A socket is shut down only while its entry is listed, and only under cs_rpcConnections;
// the entry is removed under the same lock before the socket is closed.
static const int RPC_READ_TIMEOUT = 30; // seconds to deliver one complete request

#ifdef WIN32
typedef SOCKET rpc_socket_t;	// asio's Windows native_handle_type converts to SOCKET
#else
typedef int rpc_socket_t;
#endif

struct RPCConnectionState
{
	rpc_socket_t hSocket;
	std::string strPeer;
	bool fReading;		// waiting for or reading a request: the timeout applies
	bool fShutdown;		// shut down by the timeout or by StopRPCThreads
	std::chrono::steady_clock::time_point tDeadline;
};

typedef std::map<AcceptedConnection*, RPCConnectionState> map_rpc_connections_t;

static boost::mutex cs_rpcConnections;
static map_rpc_connections_t mapRPCConnections;
static bool fRPCConnectionsStopping = false;
static boost::thread* rpc_watchdog_thread = NULL;

// v2.0.0.9 rc12: make a read blocked on this socket, and any later read, return at once.
// shutdown() does not block.
static void RPCShutdownSocket(rpc_socket_t hSocket)
{
#ifdef WIN32
	::shutdown(hSocket, SD_BOTH);

	// Windows: also cancel a recv() already blocked in the worker thread (CancelIoEx, Vista and later)
	typedef BOOL (WINAPI *PCANCELIOEX)(HANDLE, LPOVERLAPPED);

	static PCANCELIOEX cancelIoEx = (PCANCELIOEX)GetProcAddress(GetModuleHandleA("Kernel32.dll"), "CancelIoEx");

	if (cancelIoEx != NULL)
	{
		cancelIoEx(reinterpret_cast<HANDLE>(hSocket), NULL);
	}
#else
	::shutdown(hSocket, SHUT_RDWR);
#endif
}

static void RPCConnectionAdd(AcceptedConnection* conn, rpc_socket_t hSocket, const std::string& strPeer)
{
	RPCConnectionState state;

	state.hSocket = hSocket;
	state.strPeer = strPeer;
	state.fReading = false;
	state.fShutdown = false;

	boost::mutex::scoped_lock lock(cs_rpcConnections);

	mapRPCConnections[conn] = state;
}

static void RPCConnectionRemove(AcceptedConnection* conn)
{
	boost::mutex::scoped_lock lock(cs_rpcConnections);

	mapRPCConnections.erase(conn);
}

// v2.0.0.9 rc12: start the timeout for one request. False when the server is stopping.
static bool RPCConnectionReadBegin(AcceptedConnection* conn)
{
	boost::mutex::scoped_lock lock(cs_rpcConnections);

	if (fRPCConnectionsStopping)
	{
		return false;
	}

	map_rpc_connections_t::iterator it = mapRPCConnections.find(conn);

	if (it != mapRPCConnections.end())
	{
		it->second.fReading = true;
		it->second.tDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(RPC_READ_TIMEOUT);
	}

	return true;
}

// v2.0.0.9 rc12: the request has been read; stop the timeout. False if the socket
// was shut down meanwhile (timeout or stop): the request is then not run.
static bool RPCConnectionReadEnd(AcceptedConnection* conn)
{
	boost::mutex::scoped_lock lock(cs_rpcConnections);

	map_rpc_connections_t::iterator it = mapRPCConnections.find(conn);

	if (it == mapRPCConnections.end())
	{
		return true;
	}

	it->second.fReading = false;

	return !it->second.fShutdown;
}

// v2.0.0.9 rc12: shut down connections still reading a request past the deadline.
// fStop (StopRPCThreads): every connection reading a request, and refuse further reads.
static void RPCConnectionsShutdown(bool fStop)
{
	std::vector<std::string> vTimedOut;

	{
		boost::mutex::scoped_lock lock(cs_rpcConnections);

		const std::chrono::steady_clock::time_point tNow = std::chrono::steady_clock::now();

		if (fStop)
		{
			fRPCConnectionsStopping = true;
		}

		for (map_rpc_connections_t::iterator it = mapRPCConnections.begin(); it != mapRPCConnections.end(); ++it)
		{
			RPCConnectionState& state = it->second;

			// Already shut down but still reading: wake it again (Windows: see RPCShutdownSocket)
			if (!state.fReading || (!fStop && !state.fShutdown && tNow < state.tDeadline))
			{
				continue;
			}

			if (!state.fShutdown && !fStop)
			{
				vTimedOut.push_back(state.strPeer);
			}

			state.fShutdown = true;

			// Under the lock: a listed socket has not been closed yet
			RPCShutdownSocket(state.hSocket);
		}
	}

	for (const std::string& strPeer : vTimedOut)
	{
		LogPrint("rpc", "ThreadRPCServer: closed connection from %s, no complete request within %d s\n", strPeer, RPC_READ_TIMEOUT);
	}
}

// v2.0.0.9 rc12: timeout thread. Separate from the RPC workers, which may all be blocked in reads.
static void RPCConnectionWatchdog()
{
	try
	{
		while (true)
		{
			MilliSleep(1000);

			RPCConnectionsShutdown(false);
		}
	}
	catch (const boost::thread_interrupted&)
	{
	}
}

// v2.0.0.9 rc12: keeps a connection listed for as long as ServiceConnection runs on it
class RPCConnectionScope
{
private:
	AcceptedConnection* conn;

public:
	RPCConnectionScope(AcceptedConnection* connIn, AcceptedConnectionImpl<boost::asio::ip::tcp>* tcp_conn) : conn(connIn)
	{
		if (tcp_conn)
		{
			RPCConnectionAdd(conn, tcp_conn->sslStream.lowest_layer().native_handle(), tcp_conn->peer_address_to_string());
		}
	}

	~RPCConnectionScope()
	{
		RPCConnectionRemove(conn);
	}
};

// Forward declaration required for RPCListen
template <typename Protocol>
static void RPCAcceptHandler(boost::shared_ptr<boost::asio::basic_socket_acceptor<Protocol>> acceptor,
		boost::asio::ssl::context& context, bool fUseSSL, AcceptedConnection* conn, const boost::system::error_code& error);

/**
 * Sets up I/O resources to accept and handle a new connection.
 */
template <typename Protocol>
static void RPCListen(boost::shared_ptr<boost::asio::basic_socket_acceptor<Protocol>> acceptor,
		boost::asio::ssl::context& context, const bool fUseSSL)
{
	AcceptedConnectionImpl<Protocol>* conn = new AcceptedConnectionImpl<Protocol>(GetIOServiceFromPtr(acceptor), context, fUseSSL);

	acceptor->async_accept(
		conn->sslStream.lowest_layer(),
		conn->peer,
		boost::bind(
			&RPCAcceptHandler<Protocol>,
			acceptor,
			boost::ref(context),
			fUseSSL,
			conn,
			boost::asio::placeholders::error
		)
	);
}

/**
 * Accept and handle incoming connection.
 */
template <typename Protocol>
static void RPCAcceptHandler(boost::shared_ptr<boost::asio::basic_socket_acceptor<Protocol>> acceptor,
		boost::asio::ssl::context& context, const bool fUseSSL, AcceptedConnection* conn, const boost::system::error_code& error)
{
	// Immediately start accepting new connections, except when we're cancelled or our socket is closed.
	if (error != boost::asio::error::operation_aborted && acceptor->is_open())
	{
		RPCListen(acceptor, context, fUseSSL);
	}

	AcceptedConnectionImpl<boost::asio::ip::tcp>* tcp_conn = dynamic_cast< AcceptedConnectionImpl<boost::asio::ip::tcp>* >(conn);

	// TODO: Actually handle errors
	if (error)
	{
		delete conn;
	}
	// Restrict callers by IP.  It is important to
	// do this before starting client thread, to filter out
	// certain DoS and misbehaving clients.
	else if (tcp_conn && !ClientAllowed(tcp_conn->peer.address()))
	{
		// Only send a 403 if we're not using SSL to prevent a DoS during the SSL handshake.
		if (!fUseSSL)
		{
			conn->stream() << HTTPReply(HTTP_FORBIDDEN, "", false) << std::flush;
		}
		
		delete conn;
	}
	else
	{
		{
			// v2.0.0.9 rc12: listed while serviced; removed before the socket is closed below
			RPCConnectionScope scope(conn, tcp_conn);
			
			ServiceConnection(conn);
		}
		
		conn->close();
		
		delete conn;
	}
}

// v2.0.0.9 W-16: is this -rpcallowip entry unable to match anything but loopback?
//
// Entries are glob patterns, matched by WildcardMatch() against
// address.to_string() in ClientAllowed().  An entry counts as loopback-only iff
// it is exactly "::1" or begins with the literal "127." -- any IPv4 string with
// that prefix is in 127.0.0.0/8.
//
// >>> DELIBERATELY CONSERVATIVE. <<<  Everything else is treated as REMOTE,
// including patterns that might happen to match only loopback ("127*",
// "0:0:0:0:0:0:0:1", "?27.0.0.1").  The two ways to be wrong are not equal:
//   - calling a remote entry loopback would bind RPC to loopback and SILENTLY
//     CUT OFF an operator's monitoring host;
//   - calling a loopback entry remote merely keeps today's any-interface bind.
// So when in doubt, answer "remote".
static bool IsLoopbackOnlyAllowEntry(const std::string& strAllow)
{
	return strAllow == "::1" || strAllow.compare(0, 4, "127.") == 0;
}

void StartRPCThreads()
{
	strRPCUserColonPass = mapArgs["-rpcuser"] + ":" + mapArgs["-rpcpassword"];

	if(
		(
			(mapArgs["-rpcpassword"] == "") ||
			(mapArgs["-rpcuser"] == mapArgs["-rpcpassword"])
		) &&
		Params().RequireRPCPassword()
	)
	{
		unsigned char rand_pwd[32];
		GetRandBytes(rand_pwd, 32);
		std::string strWhatAmI = "To use DigitalNoted";
		
		if (mapArgs.count("-server"))
		{
			strWhatAmI = strprintf(ui_translate("To use the %s option"), "\"-server\"");
		}
		else if (mapArgs.count("-daemon"))
		{
			strWhatAmI = strprintf(ui_translate("To use the %s option"), "\"-daemon\"");
		}
		
		// v2.0.0.9 rc12: the suggested password is never written to debug.log.  The
		// GUI shows this message only in a dialog.  DigitalNoted logs its message
		// boxes, so there the message leaves the password out and it is printed
		// to the console (stderr) only.
		const std::string strSuggested = EncodeBase58(&rand_pwd[0],&rand_pwd[0]+32);

		uiInterface.ThreadSafeMessageBox(
			strprintf(
				ui_translate(
					"%s, you must set a rpcpassword in the configuration file:\n"
					"%s\n"
					"It is recommended you use the following random password:\n"
					"rpcuser=DigitalNoterpc\n"
					"rpcpassword=%s\n"
					"(you do not need to remember this password)\n"
					"The username and password MUST NOT be the same.\n"
					"If the file does not exist, create it with owner-readable-only file permissions.\n"
					"It is also recommended to set alertnotify so you are notified of problems;\n"
					"for example: alertnotify=echo %%s | mail -s \"DigitalNote Alert\" admin@foo.com\n"
				),
				strWhatAmI,
				GetConfigFile().string(),
				fHaveGUI ? strSuggested : std::string("(printed below on the console; not written to debug.log)")
			),
			"",
			CClientUIInterface::MSG_ERROR
		);

		if (!fHaveGUI)
		{
			fprintf(stderr, "Suggested: rpcpassword=%s\n", strSuggested.c_str());
		}
		
		StartShutdown();
		
		return;
	}

	assert(rpc_io_service == NULL);

	rpc_io_service = new ioContext();
	rpc_ssl_context = new boost::asio::ssl::context(boost::asio::ssl::context::sslv23);

	const bool fUseSSL = GetBoolArg("-rpcssl", false);

	if (fUseSSL)
	{
		rpc_ssl_context->set_options(boost::asio::ssl::context::no_sslv2 | boost::asio::ssl::context::no_sslv3);

		boost::filesystem::path pathCertFile(GetArg("-rpcsslcertificatechainfile", "server.cert"));
		
		if (!pathCertFile.is_absolute())
		{
			pathCertFile = boost::filesystem::path(GetDataDir()) / pathCertFile;
		}
		
		if (boost::filesystem::exists(pathCertFile))
		{
			// v2.0.0.9 rc12: an unreadable file is logged like a missing one, not thrown
			boost::system::error_code ecCert;
			rpc_ssl_context->use_certificate_chain_file(pathCertFile.string(), ecCert);

			if (ecCert)
			{
				LogPrintf("ThreadRPCServer ERROR: could not load server certificate file %s: %s\n", pathCertFile.string(), ecCert.message());
			}
		}
		else
		{
			LogPrintf("ThreadRPCServer ERROR: missing server certificate file %s\n", pathCertFile.string());
		}
		
		boost::filesystem::path pathPKFile(GetArg("-rpcsslprivatekeyfile", "server.pem"));
		
		if (!pathPKFile.is_absolute())
		{
			pathPKFile = boost::filesystem::path(GetDataDir()) / pathPKFile;
		}
		
		if (boost::filesystem::exists(pathPKFile))
		{
			// v2.0.0.9 rc12: an unreadable file is logged like a missing one, not thrown
			boost::system::error_code ecKey;
			rpc_ssl_context->use_private_key_file(pathPKFile.string(), boost::asio::ssl::context::pem, ecKey);

			if (ecKey)
			{
				LogPrintf("ThreadRPCServer ERROR: could not load server private key file %s: %s\n", pathPKFile.string(), ecKey.message());
			}
		}
		else
		{
			LogPrintf("ThreadRPCServer ERROR: missing server private key file %s\n", pathPKFile.string());
		}
		
		std::string strCiphers = GetArg("-rpcsslciphers", "TLSv1.2+HIGH:TLSv1+HIGH:!SSLv3:!SSLv2:!aNULL:!eNULL:!3DES:@STRENGTH");
		SSL_CTX_set_cipher_list(rpc_ssl_context->native_handle(), strCiphers.c_str());
	}

	// Try a dual IPv6/IPv4 socket, falling back to separate IPv4 and IPv6 sockets
	// v2.0.0.9 W-16: bind loopback unless the allow-list actually grants a
	// REMOTE address.
	//
	// This was:   const bool loopback = !mapArgs.count("-rpcallowip");
	//
	// ANY -rpcallowip value -- including 127.0.0.1 -- switched the listener to
	// the any-address on both families.  The default-config writer and the Qt
	// masternode template both emitted rpcallowip=127.0.0.1, so every node set up
	// the standard way had RPC listening on its public interfaces.  Observed on a
	// 20-node host: every RPC port listening on *, with no firewall in front.
	// The allow-list check and the password still stood behind it -- exposed,
	// not open -- but it handed the RPC/HTTP parser to the internet for nothing.
	//
	// And the line was never needed: ClientAllowed() accepts 127.0.0.0/8 and ::1
	// unconditionally, before the allow-list is consulted.
	//
	// STRICTLY SAFE: an allow-list containing only loopback entries already
	// REJECTS every remote client in ClientAllowed().  Binding loopback in that
	// case removes nothing usable -- a remote caller goes from "TCP connect, then
	// 403" to "connection refused".  Any list with a remote entry binds exactly
	// as before, so deliberate remote-RPC setups are untouched.
	//
	// There is still no -rpcbind option; adding one is separate work.
	bool loopback = true;

	for (const std::string& strAllow : mapMultiArgs["-rpcallowip"])
	{
		if (!IsLoopbackOnlyAllowEntry(strAllow))
		{
			loopback = false;
			break;
		}
	}

	LogPrintf("StartRPCThreads : RPC listening on %s (-rpcallowip entries: %u)\n",
		loopback ? "loopback only" : "all interfaces",
		(unsigned int)mapMultiArgs["-rpcallowip"].size());
	boost::asio::ip::address bindAddress = loopback ? boost::asio::ip::address_v6::loopback() : boost::asio::ip::address_v6::any();
	boost::asio::ip::tcp::endpoint endpoint(bindAddress, GetArg("-rpcport", Params().RPCPort()));
	boost::system::error_code v6_only_error;
	boost::shared_ptr<boost::asio::ip::tcp::acceptor> acceptor(new boost::asio::ip::tcp::acceptor(*rpc_io_service));

	bool fListening = false;
	std::string strerr;

	try
	{
		acceptor->open(endpoint.protocol());
		acceptor->set_option(boost::asio::ip::tcp::acceptor::reuse_address(true));

		// Try making the socket dual IPv6/IPv4 (if listening on the "any" address)
		acceptor->set_option(boost::asio::ip::v6_only(loopback), v6_only_error);

		acceptor->bind(endpoint);
		acceptor->listen(boost::asio::socket_base::max_listen_connections);

		RPCListen(acceptor, *rpc_ssl_context, fUseSSL);

		fListening = true;
	}
	catch(boost::system::system_error &e)
	{
		strerr = strprintf(ui_translate("An error occurred while setting up the RPC port %u for listening on IPv6, falling back to IPv4: %s"), endpoint.port(), e.what());
	}

	try
	{
		// If dual IPv6/IPv4 failed (or we're opening loopback interfaces only), open IPv4 separately
		if (!fListening || loopback || v6_only_error)
		{
			bindAddress = loopback ? boost::asio::ip::address_v4::loopback() : boost::asio::ip::address_v4::any();
			endpoint.address(bindAddress);

			acceptor.reset(new boost::asio::ip::tcp::acceptor(*rpc_io_service));
			acceptor->open(endpoint.protocol());
			acceptor->set_option(boost::asio::ip::tcp::acceptor::reuse_address(true));
			acceptor->bind(endpoint);
			acceptor->listen(boost::asio::socket_base::max_listen_connections);

			RPCListen(acceptor, *rpc_ssl_context, fUseSSL);

			fListening = true;
		}
	}
	catch(boost::system::system_error &e)
	{
		strerr = strprintf(ui_translate("An error occurred while setting up the RPC port %u for listening on IPv4: %s"), endpoint.port(), e.what());
	}

	if (!fListening)
	{
		uiInterface.ThreadSafeMessageBox(strerr, "", CClientUIInterface::MSG_ERROR);
		
		StartShutdown();
		
		return;
	}

	rpc_worker_group = new boost::thread_group();

	for (int i = 0; i < GetArg("-rpcthreads", 4); i++)
	{
		rpc_worker_group->create_thread(boost::bind(&ioContext::run, rpc_io_service));
	}

	// v2.0.0.9 rc12: request read timeout
	rpc_watchdog_thread = new boost::thread(&RPCConnectionWatchdog);
}

void StopRPCThreads()
{
	if (rpc_io_service == NULL)
	{
		return;
	}

	// v2.0.0.9 rc12: wake workers waiting for or reading a request, and refuse
	// further reads, so join_all() below does not wait on an idle connection
	RPCConnectionsShutdown(true);

	deadlineTimers.clear();
	rpc_io_service->stop();

	if (rpc_worker_group != NULL)
	{
		rpc_worker_group->join_all();
	}

	delete rpc_worker_group;
	rpc_worker_group = NULL;

	// v2.0.0.9 rc12: stop the timeout thread
	if (rpc_watchdog_thread != NULL)
	{
		rpc_watchdog_thread->interrupt();
		rpc_watchdog_thread->join();
	}

	delete rpc_watchdog_thread;
	rpc_watchdog_thread = NULL;

	{
		boost::mutex::scoped_lock lock(cs_rpcConnections);

		fRPCConnectionsStopping = false;
	}

	delete rpc_ssl_context;
	rpc_ssl_context = NULL;

	delete rpc_io_service;
	rpc_io_service = NULL;
}

void RPCRunHandler(const boost::system::error_code& err, boost::function<void(void)> func)
{
	if (!err)
	{
		func();
	}
}

void RPCRunLater(const std::string& name, boost::function<void(void)> func, int64_t nSeconds)
{
	assert(rpc_io_service != NULL);

	if (deadlineTimers.count(name) == 0)
	{
		deadlineTimers.insert(
			std::make_pair(
				name,
				share_ptr_deadline_timer_t(new boost::asio::steady_timer(*rpc_io_service))
			)
		);
	}

	deadlineTimers[name]->expires_after(std::chrono::seconds(nSeconds));
	deadlineTimers[name]->async_wait(
		boost::bind(
			&RPCRunHandler,
			boost::placeholders::_1,
			func
		)
	);
}

static json_spirit::Object JSONRPCExecOne(const json_spirit::Value& req)
{
	json_spirit::Object rpc_result;
	JSONRequest jreq;

	try
	{
		jreq.parse(req);

		json_spirit::Value result = tableRPC.execute(jreq.strMethod, jreq.params);
		rpc_result = JSONRPCReplyObj(result, json_spirit::Value::null, jreq.id);
	}
	catch (json_spirit::Object& objError)
	{
		rpc_result = JSONRPCReplyObj(json_spirit::Value::null, objError, jreq.id);
	}
	catch (std::exception& e)
	{
		rpc_result = JSONRPCReplyObj(json_spirit::Value::null, JSONRPCError(RPC_PARSE_ERROR, e.what()), jreq.id);
	}

	return rpc_result;
}

static std::string JSONRPCExecBatch(const json_spirit::Array& vReq)
{
	json_spirit::Array ret;

	for (unsigned int reqIdx = 0; reqIdx < vReq.size(); reqIdx++)
	{
		ret.push_back(JSONRPCExecOne(vReq[reqIdx]));
	}

	return write_string(json_spirit::Value(ret), false) + "\n";
}

void ServiceConnection(AcceptedConnection *conn)
{
	bool fRun = true;
	while (fRun)
	{
		int nProto = 0;
		std::map<std::string, std::string> mapHeaders;
		std::string strRequest, strMethod, strURI;

		// v2.0.0.9 rc12: the read timeout runs from here until the request has been read
		if (!RPCConnectionReadBegin(conn))
		{
			break;
		}

		// Read HTTP request line
		if (!ReadHTTPRequestLine(conn->stream(), nProto, strMethod, strURI))
		{
			break;
		}
		
		// Read HTTP message headers and body
		int nReadStatus = ReadHTTPMessage(conn->stream(), mapHeaders, strRequest, nProto, MAX_MESSAGE_SIZE);

		// v2.0.0.9 rc12: no timeout while the command runs or the reply is written.
		// A request whose socket was shut down (timeout or stop) is not run.
		if (!RPCConnectionReadEnd(conn))
		{
			break;
		}

		// v2.0.0.9 rc12: a header line or the header count is over the limit
		if (nReadStatus == HTTP_BAD_REQUEST)
		{
			conn->stream() << HTTPReply(HTTP_BAD_REQUEST, "", false) << std::flush;
			
			break;
		}

		if (strURI != "/") {
			conn->stream() << HTTPReply(HTTP_NOT_FOUND, "", false) << std::flush;
			
			break;
		}

		// Check authorization
		if (mapHeaders.count("authorization") == 0)
		{
			conn->stream() << HTTPReply(HTTP_UNAUTHORIZED, "", false) << std::flush;
			
			break;
		}
		
		if (!HTTPAuthorized(mapHeaders))
		{
			LogPrintf("ThreadRPCServer incorrect password attempt from %s\n", conn->peer_address_to_string());
			
			/**
				Deter brute-forcing passwords.
				v2.0.0.9 rc12: on every failed attempt; was only when
				rpcpassword was shorter than 20 characters.
			*/
			MilliSleep(250);
			
			conn->stream() << HTTPReply(HTTP_UNAUTHORIZED, "", false) << std::flush;
			
			break;
		}
		
		if (mapHeaders["connection"] == "close")
		{
			fRun = false;
		}
		
		JSONRequest jreq;
		
		try
		{
			// Parse request
			json_spirit::Value valRequest;
			if (!read_string(strRequest, valRequest))
			{
				throw JSONRPCError(RPC_PARSE_ERROR, "Parse error");
			}
			
			std::string strReply;

			// singleton request
			if (valRequest.type() == json_spirit::obj_type)
			{
				jreq.parse(valRequest);

				json_spirit::Value result = tableRPC.execute(jreq.strMethod, jreq.params);

				// Send reply
				strReply = JSONRPCReply(result, json_spirit::Value::null, jreq.id);

			// array of requests
			}
			else if (valRequest.type() == json_spirit::array_type)
			{
				strReply = JSONRPCExecBatch(valRequest.get_array());
			}
			else
			{
				throw JSONRPCError(RPC_PARSE_ERROR, "Top-level object parse error");
			}
			
			conn->stream() << HTTPReply(HTTP_OK, strReply, fRun) << std::flush;
		}
		catch (json_spirit::Object& objError)
		{
			ErrorReply(conn->stream(), objError, jreq.id);
			
			break;
		}
		catch (std::exception& e)
		{
			ErrorReply(conn->stream(), JSONRPCError(RPC_PARSE_ERROR, e.what()), jreq.id);
			
			break;
		}
	}
}

std::string HelpExampleCli(const std::string &methodname, const std::string &args)
{
	return "> DigitalNoted " + methodname + " " + args + "\n";
}

std::string HelpExampleRpc(const std::string &methodname, const std::string &args)
{
	return "> curl --user myusername --data-binary '{\"jsonrpc\": \"1.0\", \"id\":\"curltest\", "
	"\"method\": \"" + methodname + "\", \"params\": [" + args + "] }' -H 'content-type: text/plain;' http://127.0.0.1:" +
	strprintf("%d", Params().RPCPort()) + "/\n";	// v2.0.0.9 rc9 (review 2 3.#24): was Dash's 9998
}

