#include "compat.h"

#include <fstream>
#include <iomanip>
#include <limits>
#include <boost/lexical_cast.hpp>

#include "enums/rpcerrorcode.h"
#include "init.h"
#include "cactivemasternode.h"
#include "rpcserver.h"
#include "util.h"
#include "cwallet.h"
#include "cwallettx.h"
#include "creservekey.h"
#include "coutput.h"
#include "script.h"
#include "net/cnode.h"
#include "net.h"
#include "ckey.h"
#include "version.h"
#include "clientversion.h"
#include "spork.h"
#include "main_extern.h"
#include "cblockindex.h"
#include "cblock.h"
#include "cmasternode.h"
#include "cmasternodeman.h"
#include "cmasternodepayments.h"
#include "cmasternodevotetracker.h"
#include "cmasternodeconfig.h"
#include "cmasternodeconfigentry.h"
#include "masternode.h"
#include "masternodeman.h"
#include "masternodeconfig.h"
#include "masternode_extern.h"
#include "cmnenginesigner.h"
#include "mnengine_extern.h"
#include "cdigitalnotesecret.h"
#include "cdigitalnoteaddress.h"
#include "cnodestination.h"
#include "ckeyid.h"
#include "cscriptid.h"
#include "cstealthaddress.h"
#include "thread.h"
#include "rpcprotocol.h"
#include "netbase.h"

void SendMoney(const CTxDestination &address, CAmount nValue, CWalletTx& wtxNew, AvailableCoinsType coin_type=ALL_COINS)
{
	// Check amount
	if (nValue <= 0)
	{
		throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid amount");
	}

	if (nValue > pwalletMain->GetBalance())
	{
		throw JSONRPCError(RPC_WALLET_INSUFFICIENT_FUNDS, "Insufficient funds");
	}

	std::string strError;
	if (pwalletMain->IsLocked())
	{
		strError = "Error: Wallet locked, unable to create transaction!";
		
		LogPrintf("SendMoney() : %s", strError);
		
		throw JSONRPCError(RPC_WALLET_ERROR, strError);
	}

	// Parse DigitalNote address
	CScript scriptPubKey = GetScriptForDestination(address);

	// Create and send the transaction
	CReserveKey reservekey(pwalletMain);
	int64_t nFeeRequired;
	std::string sNarr;

	if (!pwalletMain->CreateTransaction(scriptPubKey, nValue, sNarr, wtxNew, reservekey, nFeeRequired, NULL))
	{
		if (nValue + nFeeRequired > pwalletMain->GetBalance())
		{
			strError = strprintf(
				"Error: This transaction requires a transaction fee of at least %s because of its amount, complexity, or use of recently received funds!",
				FormatMoney(nFeeRequired)
			);
		}
		
		LogPrintf("SendMoney() : %s\n", strError);
		
		throw JSONRPCError(RPC_WALLET_ERROR, strError);
	}

	if (!pwalletMain->CommitTransaction(wtxNew, reservekey))
	{
		throw JSONRPCError(
			RPC_WALLET_ERROR,
			"Error: The transaction was rejected! This might happen if some of the coins in your wallet were already spent, such as if you used a copy of wallet.dat and coins were spent in the copy but not marked as spent here."
		);
	}
}

// v2.0.0.9 rc12: masternode start*/stop* unlock a locked wallet with the given
// passphrase.  This relocks it when the command returns, by any path, and only
// if the command itself unlocked it; a wallet that was already unlocked (fully
// or for staking only) is left as it was.
class CMasternodeRpcUnlock
{
private:
	bool fUnlocked;

public:
	CMasternodeRpcUnlock() : fUnlocked(false) {}

	bool Unlock(const SecureString& strWalletPass)
	{
		if (!pwalletMain->Unlock(strWalletPass))
		{
			return false;
		}

		fUnlocked = true;

		return true;
	}

	~CMasternodeRpcUnlock()
	{
		if (fUnlocked)
		{
			pwalletMain->Lock();
		}
	}
};

json_spirit::Value masternode(const json_spirit::Array& params, bool fHelp)
{
	std::string strCommand;

	if (params.size() >= 1)
	{
		strCommand = params[0].get_str();
	}

	if( fHelp ||
		(
			strCommand != "count" &&
			strCommand != "current" &&
			strCommand != "debug" &&
			strCommand != "genkey" &&
			strCommand != "enforce" &&
			strCommand != "list" &&
			strCommand != "list-conf" &&
			strCommand != "start" &&
			strCommand != "start-alias" &&
			strCommand != "start-many" &&
			strCommand != "status" &&
			strCommand != "stop" &&
			strCommand != "stop-alias" &&
			strCommand != "stop-many" &&
			strCommand != "winners" &&
			strCommand != "connect" &&
			strCommand != "outputs" &&
			strCommand != "vote-many" &&
			strCommand != "vote" &&
			strCommand != "gen-config"
		)
	)
	{
		throw std::runtime_error(
			"masternode \"command\"... ( \"passphrase\" )\n"
			"Set of commands to execute masternode related actions\n"
			"\nArguments:\n"
			"1. \"command\"        (string or set of strings, required) The command to execute\n"
			"2. \"passphrase\"     (string, optional) The wallet passphrase\n"
			"\nAvailable commands:\n"
			"  count        - Print number of all known masternodes (optional: 'enabled', 'both')\n"
			"  current      - Print the highest-scoring masternode (InstantX rank; NOT the next payee)\n"
			"  debug        - Print masternode status\n"
			"  genkey       - Generate new masternodeprivkey\n"
			"  enforce      - Print the masternode-payment enforcement start time (a fixed value)\n"
			"  list         - Print list of all known masternodes (see masternodelist for more info)\n"
			"  list-conf    - Print masternode.conf in JSON format\n"
			"  outputs      - Print masternode compatible outputs\n"
			"  start        - Start masternode configured in DigitalNote.conf\n"
			"  start-alias  - Start single masternode by assigned alias configured in masternode.conf\n"
			"  start-many   - Start all masternodes configured in masternode.conf\n"
			"  status       - Print masternode status information\n"
			"  stop         - Stop masternode configured in DigitalNote.conf\n"
			"  stop-alias   - Stop single masternode by assigned alias configured in masternode.conf\n"
			"  stop-many    - Stop all masternodes configured in masternode.conf\n"
			"  winners      - Print list of masternode winners.  A height with no\n"
			"                 winner shows \"pre-activation\" (voted consensus not yet\n"
			"                 active; each producer chooses from its own list) or\n"
			"                 \"unresolved\" (active, but no voted winner available)\n"
			"  vote-many    - Vote on a DigitalNote initiative\n"
			"  vote         - Vote on a DigitalNote initiative\n"
			"  gen-config   - Generate masternode.conf of current running session.\n"
		);
	}

	CMasternodeRpcUnlock unlockGuard; // v2.0.0.9 rc12: see the class above

	if (strCommand == "stop")
	{
		if(!fMasterNode)
		{
			return "you must set masternode=1 in the configuration";
		}
		
		if(pwalletMain->IsLocked())
		{
			SecureString strWalletPass;
			strWalletPass.reserve(100);

			if (params.size() == 2)
			{
				strWalletPass = params[1].get_str().c_str();
			}
			else
			{
				throw std::runtime_error("Your wallet is locked, passphrase is required\n");
			}

			if(!unlockGuard.Unlock(strWalletPass))
			{
				return "incorrect passphrase";
			}
		}

		std::string errorMessage;
		if(!activeMasternode.StopMasterNode(errorMessage))
		{
			return "stop failed: " + errorMessage;
		}
		
		// v2.0.0.9 rc12: relocked by unlockGuard when this returns
		
		switch(activeMasternode.status)
		{
			case MASTERNODE_STOPPED:
				return "successfully stopped masternode";
			
			case MASTERNODE_NOT_CAPABLE:
				return "not capable masternode";
		}
		
		return "unknown";
	}

	if (strCommand == "stop-alias")
	{
		if (params.size() < 2)
		{
			throw std::runtime_error("command needs at least 2 parameters\n");
		}

		std::string alias = params[1].get_str().c_str();

		if(pwalletMain->IsLocked())
		{
			SecureString strWalletPass;
			strWalletPass.reserve(100);

			if (params.size() == 3)
			{
				strWalletPass = params[2].get_str().c_str();
			}
			else
			{
				throw std::runtime_error("Your wallet is locked, passphrase is required\n");
			}

			if(!unlockGuard.Unlock(strWalletPass))
			{
				return "incorrect passphrase";
			}
		}

		bool found = false;

		json_spirit::Object statusObj;
		statusObj.push_back(json_spirit::Pair("alias", alias));

		for(CMasternodeConfigEntry mne : masternodeConfig.getEntries())
		{
			if(mne.getAlias() == alias)
			{
				found = true;
				std::string errorMessage;
				bool result = activeMasternode.StopMasterNode(mne.getIp(), mne.getPrivKey(), mne.getTxHash(), mne.getOutputIndex(), errorMessage);	// v2.0.0.9 rc12: this alias's collateral, as the Masternodes page (PB-13)

				statusObj.push_back(json_spirit::Pair("result", result ? "successful" : "failed"));
				
				if(!result)
				{
					statusObj.push_back(json_spirit::Pair("errorMessage", errorMessage));
				}
				
				break;
			}
		}

		if(!found)
		{
			statusObj.push_back(json_spirit::Pair("result", "failed"));
			statusObj.push_back(json_spirit::Pair("errorMessage", "could not find alias in config. Verify with list-conf."));
		}

		// v2.0.0.9 rc12: relocked by unlockGuard when this returns
		
		return statusObj;
	}

	if (strCommand == "stop-many")
	{
		if(pwalletMain->IsLocked())
		{
			SecureString strWalletPass;
			strWalletPass.reserve(100);

			if (params.size() == 2)
			{
				strWalletPass = params[1].get_str().c_str();
			}
			else
			{
				throw std::runtime_error("Your wallet is locked, passphrase is required\n");
			}

			if(!unlockGuard.Unlock(strWalletPass))
			{
				return "incorrect passphrase";
			}
		}

		int total = 0;
		int successful = 0;
		int fail = 0;
		
		json_spirit::Object resultsObj;

		for(CMasternodeConfigEntry mne : masternodeConfig.getEntries())
		{
			total++;

			std::string errorMessage;
			bool result = activeMasternode.StopMasterNode(mne.getIp(), mne.getPrivKey(), mne.getTxHash(), mne.getOutputIndex(), errorMessage);	// v2.0.0.9 rc12: this alias's collateral, as the Masternodes page (PB-13)

			json_spirit::Object statusObj;
			statusObj.push_back(json_spirit::Pair("alias", mne.getAlias()));
			statusObj.push_back(json_spirit::Pair("result", result ? "successful" : "failed"));

			if(result)
			{
				successful++;
			}
			else
			{
				fail++;
				
				statusObj.push_back(json_spirit::Pair("errorMessage", errorMessage));
			}

			resultsObj.push_back(json_spirit::Pair("status", statusObj));
		}
		
		// v2.0.0.9 rc12: relocked by unlockGuard when this returns

		json_spirit::Object returnObj;
		
		returnObj.push_back(
			json_spirit::Pair(
				"overall", "Successfully stopped " + boost::lexical_cast<std::string>(successful) + 
				" masternodes, failed to stop " + boost::lexical_cast<std::string>(fail) +
				", total " + boost::lexical_cast<std::string>(total)
			)
		);
		returnObj.push_back(json_spirit::Pair("detail", resultsObj));

		return returnObj;
	}

	if (strCommand == "list")
	{
		json_spirit::Array newParams(params.size() - 1);
		
		std::copy(params.begin() + 1, params.end(), newParams.begin());
		
		return masternodelist(newParams, fHelp);
	}

	if (strCommand == "count")
	{
		if (params.size() > 2)
		{
			throw std::runtime_error("too many parameters\n");
		}

		if (params.size() == 2)
		{
			if(params[1] == "enabled")
			{
				return mnodeman.CountEnabled();
			}
			
			if(params[1] == "both")
			{
				return boost::lexical_cast<std::string>(mnodeman.CountEnabled()) + " / " +
						boost::lexical_cast<std::string>(mnodeman.size());
			}
		}
		
		return mnodeman.size();
	}

	if (strCommand == "start")
	{
		if(!fMasterNode)
		{
			return "you must set masternode=1 in the configuration";
		}
		
		if(pwalletMain->IsLocked())
		{
			SecureString strWalletPass;
			strWalletPass.reserve(100);

			if (params.size() == 2)
			{
				strWalletPass = params[1].get_str().c_str();
			}
			else
			{
				throw std::runtime_error("Your wallet is locked, passphrase is required\n");
			}

			if(!unlockGuard.Unlock(strWalletPass))
			{
				return "incorrect passphrase";
			}
		}

		if(activeMasternode.status != MASTERNODE_REMOTELY_ENABLED && activeMasternode.status != MASTERNODE_IS_CAPABLE)
		{
			activeMasternode.status = MASTERNODE_NOT_PROCESSED; // TODO: consider better way
			std::string errorMessage;
			
			activeMasternode.ManageStatus();
			// v2.0.0.9 rc12: relocked by unlockGuard when this returns
		}

		switch(activeMasternode.status)
		{
			case MASTERNODE_REMOTELY_ENABLED:
				return "masternode started remotely";
			
			case MASTERNODE_INPUT_TOO_NEW:
				return "masternode input must have at least 7 confirmations";
			
			case MASTERNODE_STOPPED:
				return "masternode is stopped";
			
			case MASTERNODE_IS_CAPABLE:
				return "successfully started masternode";
			
			case MASTERNODE_NOT_CAPABLE:
				return "not capable masternode: " + activeMasternode.notCapableReason;
			
			case MASTERNODE_SYNC_IN_PROCESS:
				return "sync in process. Must wait until client is synced to start.";
		}
		
		return "unknown";
	}

	if (strCommand == "start-alias")
	{
		if (params.size() < 2)
		{
			throw std::runtime_error("command needs at least 2 parameters\n");
		}

		std::string alias = params[1].get_str().c_str();

		if(pwalletMain->IsLocked())
		{
			SecureString strWalletPass;
			strWalletPass.reserve(100);

			if (params.size() == 3)
			{
				strWalletPass = params[2].get_str().c_str();
			}
			else
			{
				throw std::runtime_error("Your wallet is locked, passphrase is required\n");
			}

			if(!unlockGuard.Unlock(strWalletPass))
			{
				return "incorrect passphrase";
			}
		}

		bool found = false;

		json_spirit::Object statusObj;
		statusObj.push_back(json_spirit::Pair("alias", alias));

		for(CMasternodeConfigEntry mne : masternodeConfig.getEntries())
		{
			if(mne.getAlias() == alias)
			{
				found = true;
				std::string errorMessage;
				std::string strDonateAddress = "";
				std::string strDonationPercentage = "";

				bool result = activeMasternode.Register(mne.getIp(), mne.getPrivKey(), mne.getTxHash(), mne.getOutputIndex(), strDonateAddress, strDonationPercentage, errorMessage);

				statusObj.push_back(json_spirit::Pair("result", result ? "successful" : "failed"));
				
				if(!result)
				{
					statusObj.push_back(json_spirit::Pair("errorMessage", errorMessage));
				}
				
				break;
			}
		}

		if(!found)
		{
			statusObj.push_back(json_spirit::Pair("result", "failed"));
			statusObj.push_back(json_spirit::Pair("errorMessage", "could not find alias in config. Verify with list-conf."));
		}

		// v2.0.0.9 rc12: relocked by unlockGuard when this returns
		
		return statusObj;

	}

	if (strCommand == "start-many")
	{
		if(pwalletMain->IsLocked())
		{
			SecureString strWalletPass;
			strWalletPass.reserve(100);

			if (params.size() == 2)
			{
				strWalletPass = params[1].get_str().c_str();
			}
			else
			{
				throw std::runtime_error(
					"Your wallet is locked, passphrase is required\n"
				);
			}

			if(!unlockGuard.Unlock(strWalletPass))
			{
				return "incorrect passphrase";
			}
		}

		std::vector<CMasternodeConfigEntry> mnEntries;
		mnEntries = masternodeConfig.getEntries();

		int total = 0;
		int successful = 0;
		int fail = 0;

		json_spirit::Object resultsObj;

		for(CMasternodeConfigEntry mne : masternodeConfig.getEntries())
		{
			total++;

			std::string errorMessage;
			std::string strDonateAddress = "";
			std::string strDonationPercentage = "";

			bool result = activeMasternode.Register(mne.getIp(), mne.getPrivKey(), mne.getTxHash(), mne.getOutputIndex(), strDonateAddress, strDonationPercentage, errorMessage);

			json_spirit::Object statusObj;
			statusObj.push_back(json_spirit::Pair("alias", mne.getAlias()));
			statusObj.push_back(json_spirit::Pair("result", result ? "successful" : "failed"));

			if(result)
			{
				successful++;
			}
			else
			{
				fail++;
				
				statusObj.push_back(json_spirit::Pair("errorMessage", errorMessage));
			}

			resultsObj.push_back(json_spirit::Pair("status", statusObj));
		}
		
		// v2.0.0.9 rc12: relocked by unlockGuard when this returns

		json_spirit::Object returnObj;
		returnObj.push_back(
			json_spirit::Pair(
				"overall", "Successfully started " + boost::lexical_cast<std::string>(successful) +
				" masternodes, failed to start " + boost::lexical_cast<std::string>(fail) +
				", total " + boost::lexical_cast<std::string>(total)
			)
		);
		returnObj.push_back(json_spirit::Pair("detail", resultsObj));

		return returnObj;
	}

	if (strCommand == "debug")
	{
		switch(activeMasternode.status)
		{
			case MASTERNODE_REMOTELY_ENABLED:
				return "masternode started remotely";
			
			case MASTERNODE_INPUT_TOO_NEW:
				return "masternode input must have at least 7 confirmations";
				
			case MASTERNODE_IS_CAPABLE:
				return "successfully started masternode";
			
			case MASTERNODE_STOPPED:
				return "masternode is stopped";
			
			case MASTERNODE_NOT_CAPABLE:
				return "not capable masternode: " + activeMasternode.notCapableReason;
			
			case MASTERNODE_SYNC_IN_PROCESS:
				return "sync in process. Must wait until client is synced to start.";
		}
		
		CTxIn vin = CTxIn();
		CPubKey pubkey = CScript();
		CKey key;
		bool found = activeMasternode.GetMasterNodeVin(vin, pubkey, key);
		
		if(!found)
		{
			return "Missing masternode input, please look at the documentation for instructions on masternode creation";
		}
		else
		{
			return "No problems were found";
		}
	}

	if (strCommand == "create")
	{
		return "Not implemented yet, please look at the documentation for instructions on masternode creation";
	}

	if (strCommand == "current")
	{
		CMasternode* winner = mnodeman.GetCurrentMasterNode(1);
		
		if(winner)
		{
			json_spirit::Object obj;
			CScript pubkey;
			pubkey.SetDestination(winner->pubkey.GetID());
			CTxDestination address1;
			ExtractDestination(pubkey, address1);
			CDigitalNoteAddress address2(address1);

			obj.push_back(json_spirit::Pair("IP:port", winner->addr.ToString().c_str()));
			obj.push_back(json_spirit::Pair("protocol", (int64_t)winner->protocolVersion));
			obj.push_back(json_spirit::Pair("vin", winner->vin.prevout.hash.ToString().c_str()));
			obj.push_back(json_spirit::Pair("pubkey", address2.ToString().c_str()));
			obj.push_back(json_spirit::Pair("lastseen", (int64_t)winner->lastTimeSeen));
			obj.push_back(json_spirit::Pair("activeseconds", (int64_t)(winner->lastTimeSeen - winner->sigTime)));
			
			return obj;
		}

		return "unknown";
	}

	if (strCommand == "genkey")
	{
		CKey secret;
		
		secret.MakeNewKey(false);

		return CDigitalNoteSecret(secret).ToString();
	}

	if (strCommand == "winners")
	{
		json_spirit::Object obj;
		std::string strMode = "addr";

		// v2.0.0.9 FIX (R6 Phase 2, 2026-10-07): read the mode from params[1].
		//
		// params[0] is the SUBCOMMAND here -- strCommand is taken from it at the
		// top of this function. So `masternode winners` set strMode = "winners",
		// which matches neither "addr" nor "vin", and the success branch below
		// pushed NOTHING while the failure branch always pushed a row.
		//
		// Net effect: a height that RESOLVED printed nothing and a height that
		// did not printed "unresolved" -- so the GAPS were the successes. Observed
		// post-activation: heights 2001-2013 had resolved correctly and were
		// simply absent from the output.
		//
		// Invisible before activation, because every height took the else branch
		// and printed "pre-activation", which looked entirely correct. This path
		// had never been exercised with a resolving winner until block 2000.
		//
		// (The standalone `masternodelist` RPC below DOES take its mode from
		// params[0] -- that one is correct; only this subcommand was wrong.)
		if (params.size() >= 2)
		{
			strMode = params[1].get_str();
		}
		
		for(int nHeight = pindexBest->nHeight-10; nHeight < pindexBest->nHeight+20; nHeight++)
		{
			CScript payee;
			CTxIn vin;
			
			// v2.0.0.8 M5 follow-up: route through GetEnforcedPayee so
			// post-activation displayed "winners" reflect the voted
			// consensus.  Otherwise GetEnforcedPayee returns false (its
			// legacy GetBlockPayee fallback is always empty), giving the
			// "pre-activation" / "unresolved" rows below.
			// fQuiet: this is a read-only display loop over 30 heights, not block
			// production. Without it each call wrote up to 30 false "falling back
			// to legacy" lines into debug.log.
			if(GetEnforcedPayee(nHeight, payee, vin, true))
			{
				CTxDestination address1;
				ExtractDestination(payee, address1);
				CDigitalNoteAddress address2(address1);

				if(strMode == "addr")
				{
					obj.push_back(json_spirit::Pair(boost::lexical_cast<std::string>(nHeight), address2.ToString().c_str()));
				}
				
				if(strMode == "vin")
				{
					obj.push_back(json_spirit::Pair(boost::lexical_cast<std::string>(nHeight), vin.ToString().c_str()));
				}
			}
			else
			{
				// v2.0.0.9 W-3: say WHY there is no winner, instead of "".
				//
				// An empty string was indistinguishable from "broken".  Pre-
				// activation that is the normal case for EVERY height, because
				// GetEnforcedPayee() only returns a payee once voted consensus
				// resolves -- so operators saw 30 blank rows and reasonably
				// concluded the RPC was faulty.
				//
				//   "pre-activation"  below the voted-consensus activation height.
				//                     Each block producer picks the payee from its
				//                     own masternode list, so there is no single
				//                     network-wide answer to report.
				//   "unresolved"      at/after activation, but no voted winner is
				//                     available for this height: votes not yet in
				//                     (future heights), queue already pruned (past
				//                     heights), or the fleet is below the consensus
				//                     floor.  Deliberately NOT more specific -- this
				//                     RPC cannot tell those apart, and a confident
				//                     wrong label is worse than an honest vague one.
				//
				// Neither string can be mistaken for an address or a vin.
				//
				// >>> OUTPUT CONTRACT CHANGE. <<<  Anything that treated "any
				// non-empty value" as an address will now see these markers.  Noted
				// in the v2.0.0.9 release-notes Upgrade Notes.
				const char* strReason =
					(nHeight < GetEffectiveVotedConsensusActivationHeight())
					? "pre-activation" : "unresolved";
				obj.push_back(json_spirit::Pair(boost::lexical_cast<std::string>(nHeight), strReason));
			}
		}

		return obj;
	}

	if(strCommand == "enforce")
	{
		return (uint64_t)enforceMasternodePaymentsTime;
	}

	if(strCommand == "connect")
	{
		std::string strAddress = "";
		
		if (params.size() == 2)
		{
			strAddress = params[1].get_str().c_str();
		}
		else
		{
			throw std::runtime_error("Masternode address required\n");
		}

		CService addr = CService(strAddress);

		if(ConnectNode((CAddress)addr, NULL, true))
		{
			return "successfully connected";
		}
		else
		{
			return "error connecting";
		}
	}

	if(strCommand == "list-conf")
	{
		std::vector<CMasternodeConfigEntry> mnEntries;
		mnEntries = masternodeConfig.getEntries();

		json_spirit::Object resultObj;

		for(CMasternodeConfigEntry mne : masternodeConfig.getEntries())
		{
			json_spirit::Object mnObj;
			
			mnObj.push_back(json_spirit::Pair("alias", mne.getAlias()));
			mnObj.push_back(json_spirit::Pair("address", mne.getIp()));
			mnObj.push_back(json_spirit::Pair("privateKey", mne.getPrivKey()));
			mnObj.push_back(json_spirit::Pair("txHash", mne.getTxHash()));
			mnObj.push_back(json_spirit::Pair("outputIndex", mne.getOutputIndex()));
			
			resultObj.push_back(json_spirit::Pair("masternode", mnObj));
		}

		return resultObj;
	}

	if (strCommand == "outputs")
	{
		// Find possible candidates
		std::vector<COutput> possibleCoins = activeMasternode.SelectCoinsMasternode();
		
		json_spirit::Array results;
		
		for(COutput& out : possibleCoins)
		{
			json_spirit::Object obj;
			
			obj.push_back(json_spirit::Pair("txhash", out.tx->GetHash().ToString().c_str()));
			obj.push_back(json_spirit::Pair("outputidx", boost::lexical_cast<std::string>(out.i)));
			
			results.push_back(obj);
		}

		return results;
	}

	if(strCommand == "vote-many")
	{
		std::vector<CMasternodeConfigEntry> mnEntries;
		mnEntries = masternodeConfig.getEntries();

		if (params.size() != 2)
		{
			throw std::runtime_error("You can only vote 'yay' or 'nay'");
		}
		
		std::string vote = params[1].get_str().c_str();
		if(vote != "yay" && vote != "nay")
		{
			return "You can only vote 'yay' or 'nay'";
		}
		
		int nVote = 0;
		
		if(vote == "yay")
		{
			nVote = 1;
		}
		
		if(vote == "nay")
		{
			nVote = -1;
		}

		int success = 0;
		int failed = 0;

		json_spirit::Object resultObj;

		for(CMasternodeConfigEntry mne : masternodeConfig.getEntries())
		{
			std::string errorMessage;
			std::vector<unsigned char> vchMasterNodeSignature;
			std::string strMasterNodeSignMessage;

			CPubKey pubKeyCollateralAddress;
			CKey keyCollateralAddress;
			CPubKey pubKeyMasternode;
			CKey keyMasternode;

			if(!mnEngineSigner.SetKey(mne.getPrivKey(), errorMessage, keyMasternode, pubKeyMasternode))
			{
				printf(" Error upon calling SetKey for %s\n", mne.getAlias().c_str());
				
				failed++;
				
				continue;
			}

			CMasternode* pmn = mnodeman.Find(pubKeyMasternode);
			if(pmn == NULL)
			{
				printf("Can't find masternode by pubkey for %s\n", mne.getAlias().c_str());
				
				failed++;
				
				continue;
			}

			std::string strMessage = pmn->vin.ToString() + boost::lexical_cast<std::string>(nVote);

			if(!mnEngineSigner.SignMessage(strMessage, errorMessage, vchMasterNodeSignature, keyMasternode))
			{
				printf(" Error upon calling SignMessage for %s\n", mne.getAlias().c_str());
				
				failed++;
				
				continue;
			}

			if(!mnEngineSigner.VerifyMessage(pubKeyMasternode, vchMasterNodeSignature, strMessage, errorMessage))
			{
				printf(" Error upon calling VerifyMessage for %s\n", mne.getAlias().c_str());
				
				failed++;
				
				continue;
			}

			success++;

			//send to all peers
			LOCK(cs_vNodes);
			
			for(CNode* pnode : vNodes)
			{
				pnode->PushMessage("mvote", pmn->vin, vchMasterNodeSignature, nVote);
			}
		}

		return("Voted successfully " + boost::lexical_cast<std::string>(success) + " time(s) and failed " + boost::lexical_cast<std::string>(failed) + " time(s).");
	}

	if(strCommand == "vote")
	{
		std::vector<CMasternodeConfigEntry> mnEntries;
		mnEntries = masternodeConfig.getEntries();

		if (params.size() != 2)
		{
			throw std::runtime_error("You can only vote 'yay' or 'nay'");
		}
		
		std::string vote = params[1].get_str().c_str();
		if(vote != "yay" && vote != "nay")
		{
			return "You can only vote 'yay' or 'nay'";
		}
		
		int nVote = 0;
		
		if(vote == "yay")
		{
			nVote = 1;
		}
		
		if(vote == "nay")
		{
			nVote = -1;
		}
		
		// Choose coins to use
		CPubKey pubKeyCollateralAddress;
		CKey keyCollateralAddress;
		CPubKey pubKeyMasternode;
		CKey keyMasternode;

		std::string errorMessage;
		std::vector<unsigned char> vchMasterNodeSignature;
		std::string strMessage = activeMasternode.vin.ToString() + boost::lexical_cast<std::string>(nVote);

		if(!mnEngineSigner.SetKey(strMasterNodePrivKey, errorMessage, keyMasternode, pubKeyMasternode))
		{
			return(" Error upon calling SetKey");
		}
		
		if(!mnEngineSigner.SignMessage(strMessage, errorMessage, vchMasterNodeSignature, keyMasternode))
		{
			return(" Error upon calling SignMessage");
		}

		if(!mnEngineSigner.VerifyMessage(pubKeyMasternode, vchMasterNodeSignature, strMessage, errorMessage))
		{
			return(" Error upon calling VerifyMessage");
		}
		
		//send to all peers
		LOCK(cs_vNodes);
		
		for(CNode* pnode : vNodes)
		{
			pnode->PushMessage("mvote", activeMasternode.vin, vchMasterNodeSignature, nVote);
		}
	}

	if(strCommand == "status")
	{
		std::vector<CMasternodeConfigEntry> mnEntries;
		mnEntries = masternodeConfig.getEntries();

		CScript pubkey;
		pubkey = GetScriptForDestination(activeMasternode.pubKeyMasternode.GetID());
		
		CTxDestination address1;
		ExtractDestination(pubkey, address1);
		CDigitalNoteAddress address2(address1);

		json_spirit::Object mnObj;
		CMasternode *pmn = mnodeman.Find(activeMasternode.vin);

		mnObj.push_back(json_spirit::Pair("vin", activeMasternode.vin.ToString().c_str()));
		mnObj.push_back(json_spirit::Pair("service", activeMasternode.service.ToString().c_str()));
		mnObj.push_back(json_spirit::Pair("status", activeMasternode.status));
		//mnObj.push_back(json_spirit::Pair("pubKeyMasternode", address2.ToString().c_str()));
		
		if (pmn)
		{
			mnObj.push_back(json_spirit::Pair("pubkey", CDigitalNoteAddress(pmn->pubkey.GetID()).ToString()));
		}
		
		mnObj.push_back(json_spirit::Pair("notCapableReason", activeMasternode.notCapableReason.c_str()));

		return mnObj;
	}

	if(strCommand == "gen-config")
	{
		json_spirit::Object mnObj;
		std::string config = "<server_name> ";
		std::string strMasterNodePrivKey = GetArg("-masternodeprivkey", "");
		
		// Masternode server address
		config += activeMasternode.service.ToString();
		config += " ";
		
		// Private master node key
		if (strMasterNodePrivKey != "")
		{
			config += strMasterNodePrivKey;
			config += " ";
		}
		else
		{
			config += "<masternodeprivkey> ";
		}
		
		// 2 million coints input hash and position
		config += activeMasternode.vin.prevout.hash.ToString();
		config += " ";
		config += boost::lexical_cast<std::string>(activeMasternode.vin.prevout.n);
		
		mnObj.push_back(json_spirit::Pair("config", config.c_str()));
		
		return mnObj;
	}

	return json_spirit::Value::null;
}

json_spirit::Value masternodelist(const json_spirit::Array& params, bool fHelp)
{
	std::string strMode = "status";
	std::string strFilter = "";

	if (params.size() >= 1)
	{
		strMode = params[0].get_str();
	}

	if (params.size() == 2)
	{
		strFilter = params[1].get_str();
	}

	if (fHelp ||
		(
			strMode != "activeseconds" &&
			strMode != "donation" &&
			strMode != "full" &&
			strMode != "lastseen" &&
			strMode != "protocol" &&
			strMode != "pubkey" &&
			strMode != "rank" &&
			strMode != "status" &&
			strMode != "addr" &&
			strMode != "votes" &&
			strMode != "lastpaid"
		)
	)
	{
		throw std::runtime_error(
			"masternodelist ( \"mode\" \"filter\" )\n"
			"Get a list of masternodes in different modes\n"
			"\nArguments:\n"
			"1. \"mode\"      (string, optional/required to use filter, defaults = status) The mode to run list in\n"
			"2. \"filter\"    (string, optional) Filter results. Partial match by IP by default in all modes, additional matches in some modes\n"
			"\nAvailable modes:\n"
			"  activeseconds  - Print number of seconds masternode recognized by the network as enabled\n"
			"  donation       - Show donation settings\n"
			"  full           - Print info in format 'status protocol pubkey vin lastseen activeseconds' (can be additionally filtered, partial match)\n"
			"  lastseen       - Print timestamp of when a masternode was last seen on the network\n"
			"  protocol       - Print protocol of a masternode (can be additionally filtered, exact match)\n"
			"  pubkey         - Print public key associated with a masternode (can be additionally filtered, partial match)\n"
			"  rank           - Print rank of a masternode based on current block\n"
			"  status         - Print masternode status: ENABLED / EXPIRED / VIN_SPENT / REMOVE / POS_ERROR (can be additionally filtered, partial match)\n"
			"  addr            - Print ip address associated with a masternode (can be additionally filtered, partial match)\n"
			"  votes          - Print all masternode votes for a DigitalNote initiative (can be additionally filtered, partial match)\n"
			"  lastpaid       - The last time a node was paid on the network\n"
		);
	}

	json_spirit::Object obj;
	json_spirit::Array full_results;
	
	if (strMode == "rank" || strMode == "full")
	{
		std::vector<std::pair<int, CMasternode> > vMasternodeRanks = mnodeman.GetMasternodeRanks(pindexBest->nHeight);
		
		
		for(std::pair<int, CMasternode>& s : vMasternodeRanks)
		{
			std::string strVin = s.second.vin.prevout.ToStringShort();
			
			if(strFilter != "" && strVin.find(strFilter) == std::string::npos)
			{
				continue;
			}
			
			if(strMode == "rank")
			{
				obj.push_back(json_spirit::Pair(strVin, s.first));
			}
			else if (strMode == "full")
			{
				CMasternode& mn = s.second;
				
				CScript pubkey;
				pubkey.SetDestination(mn.pubkey.GetID());
				CTxDestination address1;
				ExtractDestination(pubkey, address1);
				CDigitalNoteAddress address2(address1);

				std::ostringstream addrStream;
				addrStream << strVin;
				
				std::string strStatus = mn.Status();
				std::string strNetwork = GetNetworkName(mn.addr.GetNetwork());
				
				json_spirit::Object output;
				output.push_back(json_spirit::Pair("rank", (strStatus == "ENABLED" ? s.first : 0)));
				output.push_back(json_spirit::Pair("network", strNetwork));
				output.push_back(json_spirit::Pair("txhash", mn.vin.prevout.hash.ToString().c_str()));
				output.push_back(json_spirit::Pair("outidx", (uint64_t)mn.vin.prevout.n));
				output.push_back(json_spirit::Pair("status", strStatus));
				output.push_back(json_spirit::Pair("addr", address2.ToString().c_str()));
				output.push_back(json_spirit::Pair("version", mn.protocolVersion));
				output.push_back(json_spirit::Pair("lastseen", (int64_t)mn.lastTimeSeen));
				output.push_back(json_spirit::Pair("activetime", (int64_t)(mn.lastTimeSeen - mn.sigTime)));
				output.push_back(json_spirit::Pair("lastpaid", (int64_t)mn.nLastPaid));
				
				full_results.push_back(output);
			}
		}
		
		if(strMode == "full")
		{
			return full_results;
		}
	}
	else
	{
		std::vector<CMasternode> vMasternodes = mnodeman.GetFullMasternodeVector();
		
		for(CMasternode& mn : vMasternodes)
		{
			std::string strVin = mn.vin.prevout.ToStringShort();
			
			if (strMode == "activeseconds")
			{
				if(strFilter !="" && strVin.find(strFilter) == std::string::npos)
				{
					continue;
				}
				
				obj.push_back(json_spirit::Pair(strVin,(int64_t)(mn.lastTimeSeen - mn.sigTime)));
			}
			else if (strMode == "donation")
			{
				CTxDestination address1;
				ExtractDestination(mn.donationAddress, address1);
				CDigitalNoteAddress address2(address1);

				if(strFilter !="" &&
					address2.ToString().find(strFilter) == std::string::npos &&
					strVin.find(strFilter) == std::string::npos
				)
				{
					continue;
				}

				std::string strOut = "";

				if(mn.donationPercentage != 0)
				{
					strOut = address2.ToString().c_str();
					strOut += ":";
					strOut += boost::lexical_cast<std::string>(mn.donationPercentage);
				}
				
				obj.push_back(json_spirit::Pair(strVin, strOut.c_str()));
			}
			else if (strMode == "lastseen")
			{
				if(strFilter !="" &&
					strVin.find(strFilter) == std::string::npos)
				{
					continue;
				}
				
				obj.push_back(json_spirit::Pair(strVin, (int64_t)mn.lastTimeSeen));
			}
			else if (strMode == "protocol")
			{
				if(strFilter !="" &&
					strFilter != boost::lexical_cast<std::string>(mn.protocolVersion) &&
					strVin.find(strFilter) == std::string::npos)
				{
					continue;
				}
				
				obj.push_back(json_spirit::Pair(strVin, (int64_t)mn.protocolVersion));
			}
			else if (strMode == "pubkey")
			{
				CScript pubkey;
				pubkey.SetDestination(mn.pubkey.GetID());
				CTxDestination address1;
				ExtractDestination(pubkey, address1);
				CDigitalNoteAddress address2(address1);

				if(strFilter !="" &&
					address2.ToString().find(strFilter) == std::string::npos &&
					strVin.find(strFilter) == std::string::npos
				)
				{
					continue;
				}
				
				obj.push_back(json_spirit::Pair(strVin, address2.ToString().c_str()));
			}
			else if(strMode == "status")
			{
				std::string strStatus = mn.Status();
				
				if(strFilter != "" &&
					strVin.find(strFilter) == std::string::npos &&
					strStatus.find(strFilter) == std::string::npos
				)
				{
					continue;
				}
				
				obj.push_back(json_spirit::Pair(strVin, strStatus.c_str()));
			}
			else if (strMode == "addr")
			{
				if(strFilter !="" &&
					mn.vin.prevout.hash.ToString().find(strFilter) == std::string::npos &&
					strVin.find(strFilter) == std::string::npos
				)
				{
					continue;
				}
				
				obj.push_back(json_spirit::Pair(strVin, mn.addr.ToString().c_str()));
			}
			else if(strMode == "votes")
			{
				std::string strStatus = "ABSTAIN";

				//voting lasts 30 days, ignore the last vote if it was older than that
				if((GetAdjustedTime() - mn.lastVote) < (60*60*30*24))
				{
					if(mn.nVote == -1)
					{
						strStatus = "NAY";
					}
					
					if(mn.nVote == 1)
					{
						strStatus = "YAY";
					}
				}

				if(
					strFilter != "" &&
					(
						strVin.find(strFilter) == std::string::npos &&
						strStatus.find(strFilter) == std::string::npos
					)
				)
				{
					continue;
				}
				
				obj.push_back(json_spirit::Pair(strVin, strStatus.c_str()));
			}
			else if(strMode == "lastpaid")
			{
				if(strFilter !="" &&
					mn.vin.prevout.hash.ToString().find(strFilter) == std::string::npos &&
					strVin.find(strFilter) == std::string::npos
				)
				{
					continue;
				}
				
				obj.push_back(json_spirit::Pair(strVin, (int64_t)mn.nLastPaid));
			}
		}
	}

	return obj;
}


// ===========================================================================
// v2.0.0.8 M1: getmnlastpaid RPC
//
// Reports chain-derived lastPaidHeight cache contents.  Useful for:
//   - Verifying initial population walk worked correctly
//   - Comparing across nodes (should match given same chain state)
//   - Debugging mapLastPaidHeight cache during testing
//
// This is read-only inspection.  It does NOT trigger any state change.
// ===========================================================================

json_spirit::Value getmnlastpaid(const json_spirit::Array& params, bool fHelp)
{
	if (fHelp || params.size() > 1)
	{
		throw std::runtime_error(
			"getmnlastpaid [\"vin\"]\n"
			"\nReports the chain-derived last-paid-height for each enabled masternode.\n"
			"\nArguments:\n"
			"1. \"vin\"        (string, optional) If supplied, only report this MN's "
			"entry.  Format: \"txid:vout\".\n"
			"\nResult:\n"
			"{\n"
			"  \"chain_height\": n,             (numeric) current chain tip height\n"
			"  \"masternodes\": [               (array) one entry per enabled masternode\n"
			"    {\n"
			"      \"vin\": \"COutPoint(txid-prefix, n)\",  (string) collateral outpoint "
			"(first 10 hex digits of the txid; the filter argument takes the full \"txid:vout\")\n"
			"      \"address\": \"...\",        (string) MN payment address\n"
			"      \"last_paid_height\": n,     (numeric) most recent payment block, "
			"or 0 if none in scanned range\n"
			"      \"blocks_since_paid\": n,    (numeric) chain_height - last_paid_height, "
			"or chain_height if never seen\n"
			"      \"voting_recently\": bool,   (boolean) true if this node holds a vote "
			"queue from this MN (queues are kept for heights down to tip - 10).  MNs that "
			"do not send vote queues always show false.\n"
			"      \"last_vote_height\": n      (numeric) highest queue height this MN has "
			"broadcast a vote queue for, in this node's tracker, or 0 if none held.\n"
			"    }, ...\n"
			"  ]\n"
			"}\n"
		);
	}

	json_spirit::Object obj;

	int chainHeight = (pindexBest != NULL) ? pindexBest->nHeight : 0;
	obj.push_back(json_spirit::Pair("chain_height", chainHeight));

	// Filter argument: optional "txid:vout" string.
	bool fHasFilter = false;
	COutPoint filterOutpoint;

	if (params.size() == 1)
	{
		std::string strVin = params[0].get_str();
		std::string::size_type colon = strVin.find(':');

		if (colon == std::string::npos)
		{
			throw std::runtime_error(
				"Invalid vin filter format -- expected \"txid:vout\""
			);
		}

		std::string strTxid = strVin.substr(0, colon);
		std::string strVout = strVin.substr(colon + 1);

		uint256 hash;
		hash.SetHex(strTxid);

		unsigned int n;
		try
		{
			n = boost::lexical_cast<unsigned int>(strVout);
		}
		catch (boost::bad_lexical_cast&)
		{
			throw std::runtime_error("Invalid vout in vin filter");
		}

		filterOutpoint = COutPoint(hash, n);
		fHasFilter = true;
	}

	json_spirit::Array masternodes;

	// Snapshot MN list to avoid holding cs across the JSON building.
	std::vector<CMasternode> snapshot = mnodeman.GetFullMasternodeVector();

	// M3 patch 1: snapshot voting activity so we can annotate each MN with
	// "is this MN actually voting within the active window."  Useful for
	// spotting MNs that send dseep but aren't operating correctly (broken
	// chain view -> votes rejected by validity window).
	std::map<COutPoint, int> voterActivity = voteTracker.GetQueueVoterActivity();

	for (CMasternode& mn : snapshot)
	{
		if (!mn.IsEnabled())
		{
			continue;
		}

		if (fHasFilter && !(mn.vin.prevout == filterOutpoint))
		{
			continue;
		}

		int lastPaidHeight = mnodeman.GetLastPaidHeight(mn.vin.prevout);
		int blocksSincePaid = (lastPaidHeight == 0) ? chainHeight : (chainHeight - lastPaidHeight);

		// Look up voting activity for this MN.  If not in voterActivity map,
		// we hold no vote queue from this MN in mapQueues (or it's an MN that
		// doesn't send queues at all).
		int lastVoteHeight = 0;
		std::map<COutPoint, int>::const_iterator vait = voterActivity.find(mn.vin.prevout);
		if (vait != voterActivity.end())
		{
			lastVoteHeight = vait->second;
		}

		// "Recently" = anywhere in the active vote-tracking window.
		// mapQueues only retains queue heights down to tip - VOTE_PAST_HORIZON,
		// so presence in voterActivity == sent a queue within that window.
		bool votingRecently = (lastVoteHeight > 0);

		json_spirit::Object entry;
		entry.push_back(json_spirit::Pair("vin", mn.vin.prevout.ToString()));
		entry.push_back(json_spirit::Pair("address", CDigitalNoteAddress(mn.pubkey.GetID()).ToString()));
		entry.push_back(json_spirit::Pair("last_paid_height", lastPaidHeight));
		entry.push_back(json_spirit::Pair("blocks_since_paid", blocksSincePaid));
		entry.push_back(json_spirit::Pair("voting_recently", votingRecently));
		entry.push_back(json_spirit::Pair("last_vote_height", lastVoteHeight));

		masternodes.push_back(entry);
	}

	obj.push_back(json_spirit::Pair("masternodes", masternodes));

	return obj;
}


// ===========================================================================
// v2.0.0.8 M3: vote-system RPCs
// ===========================================================================

static std::string ScriptToAddress(const CScript &script)
{
	CTxDestination dest;
	if (!ExtractDestination(script, dest))
	{
		return std::string("(unparseable)");
	}
	return CDigitalNoteAddress(dest).ToString();
}

json_spirit::Value getvoteinfo(const json_spirit::Array& params, bool fHelp)
{
	if (fHelp || params.size() > 1)
	{
		throw std::runtime_error(
			"getvoteinfo [height]\n"
			"\nReports the masternode voted-consensus QUEUE tally for a given\n"
			"block height (M1Q queue-based voting).  If no height is given,\n"
			"uses the NEXT block (current chain tip + 1): the height producers\n"
			"and validators ask about.  Consensus for a height is only reported\n"
			"once the tip is within 3 blocks of it, so a height further ahead\n"
			"normally shows has_consensus = false.\n"
			"\nArguments:\n"
			"1. height       (numeric, optional) The block height to inspect.\n"
			"\nResult:\n"
			"{\n"
			"  \"height\": n,                    (numeric) the queried height\n"
			"  \"eligible_voters\": n,           (numeric) MNs whose collateral is deep enough to vote for this height\n"
			"  \"queue_height_used\": n,         (numeric) the queue-height whose position was tallied (-1 if none)\n"
			"  \"position\": n,                  (numeric) position within the queue for this height (-1 if none)\n"
			"  \"queues_seen\": n,               (numeric) number of queues tallied at that queue-height\n"
			"  \"threshold_numerator\": n,       (numeric) consensus threshold (3 for 60%)\n"
			"  \"threshold_denominator\": n,     (numeric) consensus threshold (5 for 60%)\n"
			"  \"has_consensus\": bool,          (boolean) whether a payee reached the threshold (authoritative)\n"
			"  \"canonical_payee\": \"...\",     (string) winner address (only if has_consensus is true)\n"
			"  \"canonical_vote_count\": n,      (numeric) queue-votes for the winner at this position\n"
			"  \"per_payee\": [\n"
			"    {\n"
			"      \"address\": \"...\",         (string) payee address at this position\n"
			"      \"vote_count\": n,            (numeric) how many MNs queued this payee at this position\n"
			"      \"voters\": [\"...\"]         (array)  voter vins\n"
			"    }, ...\n"
			"  ]\n"
			"}\n"
		);
	}

	int targetHeight;
	if (params.size() == 1)
	{
		targetHeight = params[0].get_int();
	}
	else
	{
		if (pindexBest == NULL)
		{
			throw std::runtime_error("Chain not loaded");
		}
		// v2.0.0.9 rc9 (review 2 1.C5): default to tip + 1, the height
		// GetEnforcedPayee is asked about.  The old default (tip +
		// VOTE_LOOKAHEAD) was always beyond the commit point
		// (tip < target - VOTE_COMMIT_BUFFER), so it never showed consensus.
		targetHeight = pindexBest->nHeight + 1;
	}

	CMasternodeVoteTracker::QueueInfo info = voteTracker.GetQueueInfo(targetHeight);

	json_spirit::Object obj;
	obj.push_back(json_spirit::Pair("height", info.height));
	obj.push_back(json_spirit::Pair("eligible_voters", info.eligibleVoters));
	obj.push_back(json_spirit::Pair("queue_height_used", info.queueHeightUsed));
	obj.push_back(json_spirit::Pair("position", info.position));
	obj.push_back(json_spirit::Pair("queues_seen", info.totalQueues));
	obj.push_back(json_spirit::Pair("threshold_numerator", VOTED_CONSENSUS_THRESHOLD_NUMERATOR));
	obj.push_back(json_spirit::Pair("threshold_denominator", VOTED_CONSENSUS_THRESHOLD_DENOMINATOR));
	obj.push_back(json_spirit::Pair("has_consensus", info.hasConsensus));

	if (info.hasConsensus)
	{
		obj.push_back(json_spirit::Pair("canonical_payee", ScriptToAddress(info.canonicalPayee)));
		obj.push_back(json_spirit::Pair("canonical_vote_count", info.canonicalVoteCount));
	}

	json_spirit::Array perPayee;
	for (size_t i = 0; i < info.perPayee.size(); i++)
	{
		const CMasternodeVoteTracker::VoteInfoEntry &e = info.perPayee[i];

		json_spirit::Object entry;
		entry.push_back(json_spirit::Pair("address", ScriptToAddress(e.payeeScript)));
		entry.push_back(json_spirit::Pair("vote_count", (int)e.voterVins.size()));

		json_spirit::Array voters;
		for (std::set<COutPoint>::const_iterator vit = e.voterVins.begin();
			 vit != e.voterVins.end(); ++vit)
		{
			voters.push_back(vit->ToString());
		}
		entry.push_back(json_spirit::Pair("voters", voters));

		perPayee.push_back(entry);
	}
	obj.push_back(json_spirit::Pair("per_payee", perPayee));

	return obj;
}


// v2.0.0.9 TODO 3.19 / PhaseD S4: deployment + activation-readiness telemetry.
//
// Answers the M8 question -- "at activation_height - 2 weeks, has enough of the
// network moved to a consensus-capable build to proceed?" -- from THIS node's view.
//
// Everything here is read-only observation.  Two independent readiness signals are
// reported and they are NOT interchangeable:
//
//   peers.*        -- how much of the network we can SEE is vote-queue capable
//                     (protocol >= MIN_VOTING_PROTOCOL_VERSION = 62058, so v2.0.0.8
//                     peers count) and how much runs this build (>= PROTOCOL_VERSION).
//                     These are rollout-progress signals.  They are inherently
//                     partial: they count only our own connections.
//
//   masternodes.*  -- whether the voted-consensus DENOMINATOR can still resolve.
//                     This is the SAFETY signal and it is the one that can stall the
//                     chain: voting_eligible counts MNs whose collateral is deep
//                     enough to vote (no version filter since v2.0.0.9 -- TODO
//                     3.39), and it must stay >= MIN_ENABLED_FOR_CONSENSUS.
//                     If meets_consensus_floor goes false post-activation the chain
//                     cannot resolve a voted payee and depends on the 3.16 rescue.
json_spirit::Value getdeploymentstatus(const json_spirit::Array& params, bool fHelp)
{
	if (fHelp || params.size() != 0)
	{
		throw std::runtime_error(
			"getdeploymentstatus\n"
			"\nReports v2.0.0.9 voted-consensus deployment and activation readiness\n"
			"as seen by THIS node.  Feeds the M8 proceed/defer decision.\n"
			"\nResult:\n"
			"{\n"
			"  \"build\": {\n"
			"    \"client_version\": n,             (numeric) this node's CLIENT_VERSION\n"
			"    \"protocol_version\": n,           (numeric) this node's PROTOCOL_VERSION\n"
			"    \"consensus_capable\": bool        (boolean) true if this build has a voted-consensus activation\n"
			"                                       height scheduled on this network.  v2.0.0.9 mainnet: false\n"
			"                                       (not scheduled); testnet: true\n"
			"  },\n"
			"  \"activation\": {\n"
			"    \"scheduled\": bool,               (boolean) false if no activation height is set (mainnet in v2.0.0.9)\n"
			"    \"effective_height\": n,           (numeric) activation height in force; 2147483647 when not scheduled.\n"
			"                                       Testnet: the compiled floor, or spork-15 if it LOWERS it.\n"
			"                                       Mainnet ignores spork-15 (v2.0.0.9)\n"
			"    \"spork15_value\": n,              (numeric) raw spork-15 value (0 = unset/no override)\n"
			"    \"spork15_lowering\": bool,        (boolean) true if spork-15 is what is currently in force (testnet only)\n"
			"    \"current_height\": n,             (numeric) current chain tip\n"
			"    \"blocks_remaining\": n,           (numeric) blocks until activation (0 once activated, -1 if not scheduled)\n"
			"    \"activated\": bool                (boolean) tip >= effective activation height\n"
			"  },\n"
			"  \"peers\": {\n"
			"    \"total\": n,                      (numeric) connected peers with a negotiated version\n"
			"    \"consensus_capable\": n,          (numeric) QUEUE-capable peers: at MIN_VOTING_PROTOCOL_VERSION\n"
			"                                       (62058) or above, so able to send vote queues.  NOT the same\n"
			"                                       as build.consensus_capable; v2.0.0.8 peers DO count here.\n"
			"    \"pre_consensus\": n,              (numeric) peers below that floor\n"
			"    \"consensus_capable_share\": x.xx  (numeric) capable/total, -1 if no peers\n"
			"    \"at_current_build\": n,           (numeric) peers at PROTOCOL_VERSION or above --\n"
			"                                       an UPGRADE ADOPTION metric, not a capability one\n"
			"    \"at_current_build_share\": x.xx   (numeric) at_current_build/total, -1 if no peers\n"
			"  },\n"
			"  \"masternodes\": {\n"
			"    \"total\": n,                      (numeric) masternodes known to this node\n"
			"    \"enabled\": n,                    (numeric) enabled masternodes\n"
			"    \"voting_eligible\": n,            (numeric) MNs counting toward the consensus denominator\n"
			"                                       (collateral depth only; no version filter since v2.0.0.9)\n"
			"    \"min_voting_protocol_version\": n,(numeric) the vote-queue capability floor used by the\n"
			"                                       peer and version_drift reports (NOT PROTOCOL_VERSION)\n"
			"    \"min_required_for_consensus\": n, (numeric) MIN_ENABLED_FOR_CONSENSUS\n"
			"    \"meets_consensus_floor\": bool,   (boolean) voting_eligible >= min_required (SAFETY signal)\n"
			"    \"measured_at_height\": n          (numeric) height the eligibility was measured for (tip + 1,\n"
			"                                       the next block -- the height producers and validators ask about)\n"
			"  },\n"
			"  \"version_drift\": {                 (object) DIAGNOSTIC ONLY -- see FINDING-2026-014\n"
			"    \"observed\": n,                   (numeric) masternodes this node is CONNECTED to, so\n"
			"                                       could compare.  Coverage is partial by nature.\n"
			"    \"agree\": n,                      (numeric) advertised protocol == observed on the wire\n"
			"    \"disagree\": n,                   (numeric) they differ\n"
			"    \"crosses_floor\": n,              (numeric) Disagreements where one side is >=\n"
			"                                       min_voting_protocol_version and the other is not -- i.e.\n"
			"                                       the stamp misstates whether that daemon can vote.  Does\n"
			"                                       not change the denominator (v2.0.0.9).  Should be 0.\n"
			"    \"detail\": [ ... ]                (array) per-masternode breakdown of the disagreements\n"
			"  }\n"
			"}\n"
			"\nNOTE on version_drift: a masternode entry's protocol version is stamped by whichever\n"
			"wallet last ran 'masternode start' for it (the collateral holder), using THAT wallet's\n"
			"version -- not the version of the daemon actually running at that address.  It can\n"
			"therefore be wrong in either direction.  This section MEASURES the discrepancy; it does\n"
			"not and must not correct it (the value is inside a signed broadcast).\n"
			"\nExamples:\n"
			+ HelpExampleCli("getdeploymentstatus", "")
			+ HelpExampleRpc("getdeploymentstatus", "")
		);
	}

	if (pindexBest == NULL)
	{
		throw std::runtime_error("Chain not loaded");
	}

	json_spirit::Object result;

	// -- build ---------------------------------------------------------------
	const int effectiveActivation = GetEffectiveVotedConsensusActivationHeight();

	json_spirit::Object build;
	build.push_back(json_spirit::Pair("client_version", CLIENT_VERSION));
	build.push_back(json_spirit::Pair("protocol_version", PROTOCOL_VERSION));

	// "Consensus capable" means this build has an activation height scheduled on
	// this network.  v2.0.0.9 mainnet is NOT scheduled (INT_MAX, rc9), the same as
	// every earlier mainnet build, so this reads false there; testnet reads true.
	const bool fScheduled = (effectiveActivation != std::numeric_limits<int>::max());
	build.push_back(json_spirit::Pair("consensus_capable", fScheduled));
	result.push_back(json_spirit::Pair("build", build));

	// -- activation ----------------------------------------------------------
	const int tipHeight = pindexBest->nHeight;
	const int64_t spork15 = GetSporkValue(SPORK_15_VOTED_CONSENSUS_ACTIVATION);

	// Testnet: spork-15 may only LOWER activation -- the resolver returns the
	// spork value only when (spork > 0 && spork < floor), otherwise the compiled
	// floor.  So if the effective height equals a set spork value, the spork is in
	// force.  Mainnet ignores spork-15 (S1), so this is always false there.
	// (The compiled-in floor lives in an anonymous namespace in cblock.cpp and is
	// deliberately not exposed here; effective_height is what actually governs.)
	const bool spork15Lowering = (spork15 > 0 && (int)spork15 == effectiveActivation);

	json_spirit::Object activation;
	activation.push_back(json_spirit::Pair("scheduled", fScheduled));
	activation.push_back(json_spirit::Pair("effective_height", effectiveActivation));
	activation.push_back(json_spirit::Pair("spork15_value", spork15));
	activation.push_back(json_spirit::Pair("spork15_lowering", spork15Lowering));
	activation.push_back(json_spirit::Pair("current_height", tipHeight));

	const bool activated = (tipHeight >= effectiveActivation);
	activation.push_back(json_spirit::Pair("activated", activated));
	activation.push_back(json_spirit::Pair("blocks_remaining",
		!fScheduled ? -1 : (activated ? 0 : (effectiveActivation - tipHeight))));
	result.push_back(json_spirit::Pair("activation", activation));

	// -- peers ---------------------------------------------------------------
	// Rollout-progress signal.  Partial by nature: our own connections only.
	int peersTotal = 0;
	int peersCapable = 0;   // >= MIN_VOTING_PROTOCOL_VERSION -- can take part in voted consensus
	int peersAtBuild = 0;   // >= PROTOCOL_VERSION -- running this exact build (adoption metric)

	{
		LOCK(cs_vNodes);

		for(CNode* pnode : vNodes)
		{
			if (pnode == NULL)
			{
				continue;
			}

			// Skip peers that have not completed version negotiation -- their
			// nVersion is not yet meaningful.
			if (pnode->nVersion == 0)
			{
				continue;
			}

			peersTotal++;

			// v2.0.0.9 FINDING-2026-015: this counted >= PROTOCOL_VERSION and
			// labelled everything else "cannot activate".  That is the WRONG
			// FLOOR and it understates readiness badly.
			//
			// MIN_VOTING_PROTOCOL_VERSION stays at 62058 because v2.0.0.8 is M1Q
			// queue-capable (see version.h and masternode.h): a 2.0.0.8 peer CAN
			// send vote queues.  Measuring against PROTOCOL_VERSION measured
			// "peers running MY build" while calling it consensus capability.
			//
			// Observed on mainnet 2026-08-08: 2 of 13 by the old measure,
			// 9 of 13 by the correct one -- the difference between "nowhere near
			// ready" and "mostly ready" on a number used to judge rollout.
			//
			// The old figure is still worth having as an UPGRADE-ADOPTION metric,
			// so it is kept separately as at_current_build rather than deleted.
			if (pnode->nVersion >= MIN_VOTING_PROTOCOL_VERSION)
			{
				peersCapable++;
			}

			if (pnode->nVersion >= PROTOCOL_VERSION)
			{
				peersAtBuild++;
			}
		}
	}

	json_spirit::Object peers;
	peers.push_back(json_spirit::Pair("total", peersTotal));
	peers.push_back(json_spirit::Pair("consensus_capable", peersCapable));
	peers.push_back(json_spirit::Pair("pre_consensus", peersTotal - peersCapable));
	peers.push_back(json_spirit::Pair("consensus_capable_share",
		peersTotal > 0 ? ((double)peersCapable / (double)peersTotal) : -1.0));

	// Upgrade adoption, kept distinct from capability on purpose: "how many
	// peers run MY build" is a useful rollout number, but it is NOT the same
	// question as "how many peers can participate", and conflating the two is
	// what produced the misleading 2-of-13 reading.
	peers.push_back(json_spirit::Pair("at_current_build", peersAtBuild));
	peers.push_back(json_spirit::Pair("at_current_build_share",
		peersTotal > 0 ? ((double)peersAtBuild / (double)peersTotal) : -1.0));
	result.push_back(json_spirit::Pair("peers", peers));

	// -- version_drift (FINDING-2026-013 / FINDING-2026-014) -----------------
	//
	// PURELY DIAGNOSTIC.  Reads nothing that consensus reads and writes
	// nothing.  It exists to answer a question that is currently unanswerable:
	// HOW DIVERGENT IS THIS FLEET?
	//
	// WHY IT IS NEEDED.  A masternode entry's protocolVersion is stamped by
	// whichever wallet last ran CActiveMasternode::Register() -- the holder of
	// the collateral -- using ITS OWN compile-time PROTOCOL_VERSION
	// (cactivemasternode.cpp:466/494/507).  It therefore describes the
	// CONTROLLER, not the daemon actually serving that address, and can be
	// wrong in either direction.  Observed on mainnet 2026-08-08: entries
	// reading 62055 for 2.0.0.8 hosts, and 62059 for a host that has never run
	// 2.0.0.9.
	//
	// Until v2.0.0.9 that value was one of the two terms in
	// CountVotingEligible(), i.e. the voted-consensus DENOMINATOR -- the one
	// that was gossip rather than chain state (FINDING-2026-014).  It was
	// removed from the denominator (TODO 3.39), so this block no longer
	// describes a consensus input.  It still matters for LIVENESS: a masternode
	// whose daemon is below MIN_VOTING_PROTOCOL_VERSION is counted but cannot
	// produce a vote queue, which raises the bar the rest must clear.
	//
	// >>> THIS BLOCK DELIBERATELY DOES NOT CORRECT ANYTHING. <<<  The observed
	// version is node-local: acting on it would make any consensus input built
	// on it divergent, and protocolVersion is inside the signed dsee that dseg
	// relays alongside mn.sig, so a locally-altered value would fail signature
	// verification at every peer.  MEASURE ONLY.
	//
	// Coverage is necessarily partial -- we can only observe masternodes this
	// node currently has a connection to.  `observed` reports how many that is,
	// so a small sample is visible as a small sample rather than mistaken for a
	// clean bill of health.
	size_t mnSnapshotSize = 0;
	int driftObserved  = 0;   // we hold a live connection -- partial coverage
	int driftAgree     = 0;
	int driftDisagree  = 0;
	int driftAttested  = 0;   // masternode has SIGNED a version claim -- no connection needed
	int driftAttestDis = 0;   // ...and it disagrees with the dsee-advertised value
	int driftCrossing  = 0;   // a disagreement that CROSSES the eligibility floor
	json_spirit::Array driftDetail;

	{
		// Snapshot the list via the public accessor -- vMasternodes and cs are
		// PRIVATE members of CMasternodeMan (cmasternodeman.h:25-30), so they
		// cannot be touched directly from here.
		//
		// NOTE: GetFullMasternodeVector() does NOT take the manager lock -- it
		// calls Check() and returns the vector BY VALUE (cmasternodeman.cpp:597).
		// The copy is the snapshot.  This matches how the other callers in this
		// file already use it (:1115, :1358), and the comment at :1357 states the
		// intent: snapshot rather than hold cs while building JSON.
		//
		// Only cs_vNodes is held below, and only while reading nVersion.
		std::vector<CMasternode> mnSnapshot = mnodeman.GetFullMasternodeVector();
		mnSnapshotSize = mnSnapshot.size();

		LOCK(cs_vNodes);

		// Every masternode is evaluated, not only the connected ones.
		//
		// There are TWO independent sources of truth here and they have very
		// different coverage:
		//   observed  -- the P2P handshake version.  Requires a live connection to
		//                that masternode, so coverage is partial and varies by node.
		//   attested  -- the masternode's OWN signed mnver claim.  Propagates by
		//                relay, so it needs NO direct connection and coverage
		//                approaches the whole fleet once mnver is deployed.
		//
		// An earlier version of this block gated `attested` behind the connection
		// check, which threw away exactly the advantage mnver exists to provide.
		for(CMasternode& mn : mnSnapshot)
		{
			CNode *pnode = FindNode((CService)mn.addr);

			bool fHaveObserved = (pnode != NULL && pnode->nVersion != 0);
			// v2.0.0.9 A7: only a FRESH attestation counts.
			//
			// Identical test to the one in qt/masternodemanager.cpp.  A masternode
			// rolled back to a build without mnver keeps sending dseep but stops
			// sending mnver, so its entry survives CheckAndRemove while
			// nAttestedVersion holds a version it no longer runs.  dseep carries no
			// version field on any build, so the signal is TIMING: dseep still
			// arriving (lastTimeSeen advancing) while mnver has stopped
			// (nAttestedTime frozen).  Two ping intervals of slack absorbs one
			// dropped broadcast.
			//
			// >>> KEEP IN STEP WITH qt/masternodemanager.cpp. <<<  If the two
			// disagree, the Masternodes tab and version_drift will report different
			// fleet versions and neither will be obviously wrong.
			bool fHaveAttested =
				(mn.nAttestedVersion != 0) &&
				(mn.nAttestedTime > 0) &&
				((mn.lastTimeSeen - mn.nAttestedTime) <= (2 * MASTERNODE_PING_SECONDS));

			if (fHaveObserved)
			{
				driftObserved++;

				if (pnode->nVersion == mn.protocolVersion)
				{
					driftAgree++;
				}
				else
				{
					driftDisagree++;
				}
			}

			if (fHaveAttested)
			{
				driftAttested++;

				if (mn.nAttestedVersion != mn.protocolVersion)
				{
					driftAttestDis++;
				}
			}

			// Detail only for masternodes where SOME source disagrees with the
			// advertised value -- a fleet in agreement produces an empty array.
			bool fObservedDisagrees = fHaveObserved && (pnode->nVersion != mn.protocolVersion);
			bool fAttestedDisagrees = fHaveAttested && (mn.nAttestedVersion != mn.protocolVersion);

			if (!fObservedDisagrees && !fAttestedDisagrees)
			{
				continue;
			}

			json_spirit::Object d;

			d.push_back(json_spirit::Pair("address", mn.addr.ToString()));
			d.push_back(json_spirit::Pair("advertised", (int64_t)mn.protocolVersion));

			// 0 = no live connection, so no observed value for this masternode.
			d.push_back(json_spirit::Pair("observed",
				fHaveObserved ? (int64_t)pnode->nVersion : (int64_t)0));

			// v2.0.0.9 FINDING-2026-013: the masternode's OWN signed claim.
			// 0 = it has not attested -- either the daemon predates mnver, or we
			// have not received one yet.  A fleet-wide 0 after upgrade would itself
			// be the finding.
			//
			// A7: this is the RAW last-seen claim, reported even when stale, because
			// seeing the stale value next to attested_age_secs is what lets an
			// operator diagnose a downgraded node.  attested_fresh says whether the
			// SUMMARY counters above actually counted it -- without that flag, a
			// stale entry would show a version here while being absent from the
			// attested/attested_share totals, with nothing to explain the gap.
			d.push_back(json_spirit::Pair("attested", (int64_t)mn.nAttestedVersion));
			d.push_back(json_spirit::Pair("attested_fresh", fHaveAttested));
			d.push_back(json_spirit::Pair("attested_age_secs",
				mn.nAttestedTime > 0 ? (int64_t)(GetAdjustedTime() - mn.nAttestedTime) : (int64_t)-1));

			// Which side of the vote-queue capability floor each value falls on.
			// A disagreement that does not cross the floor is cosmetic; one that
			// does means the stamp misstates whether this daemon can vote.  (Until
			// v2.0.0.9 it also changed this node's denominator -- TODO 3.39.)
			//
			// v2.0.0.9 rc7: >>> pnode IS NULL WHENEVER WE ARE NOT PEERED WITH THIS
			// MASTERNODE. <<<  That is the normal case for most of the fleet, and it
			// is exactly when an attested-only disagreement reaches this point (a
			// daemon attesting 62059 whose controller stamped 62058).  This used to
			// read pnode->nVersion unconditionally and crashed the daemon.  Touch
			// pnode ONLY under fHaveObserved, which has already checked it.
			//
			// The crossing is judged against the BEST evidence of what the daemon
			// actually runs: a fresh signed attestation first, else the observed
			// handshake -- the same preference order as the Masternodes tab
			// (qt/masternodemanager.cpp).  Judging it against `observed` alone
			// reported a false crossing for every attested-only disagreement.
			bool advIn = (mn.protocolVersion >= MIN_VOTING_PROTOCOL_VERSION);

			d.push_back(json_spirit::Pair("advertised_counts", advIn));

			// null = no evidence from that source (no live connection / no fresh
			// attestation), so a script cannot mistake "unknown" for "false".
			d.push_back(json_spirit::Pair("observed_would_count",
				fHaveObserved ? json_spirit::Value(pnode->nVersion >= MIN_VOTING_PROTOCOL_VERSION)
							  : json_spirit::Value()));
			d.push_back(json_spirit::Pair("attested_would_count",
				fHaveAttested ? json_spirit::Value(mn.nAttestedVersion >= MIN_VOTING_PROTOCOL_VERSION)
							  : json_spirit::Value()));

			// At least one source exists here (we only get this far on a
			// disagreement), but stay defensive: fall back to the advertised value,
			// which by construction cannot cross itself.
			const int nBestVersion = fHaveAttested ? mn.nAttestedVersion
			                       : fHaveObserved ? pnode->nVersion
			                       : mn.protocolVersion;

			d.push_back(json_spirit::Pair("crosses_floor_source",
				fHaveAttested ? "attested" : fHaveObserved ? "observed" : "none"));

			bool fCrosses = (advIn != (nBestVersion >= MIN_VOTING_PROTOCOL_VERSION));

			if (fCrosses)
			{
				// Counted HERE, where the value is already known.
				//
				// This used to be tallied afterwards by walking driftDetail and
				// calling json_spirit::find_value() -- which does not compile:
				// this tree's json_spirit provides find_value() as a free
				// function in json_spirit_utils.h, NOT inside the namespace.
				// Re-parsing JSON we had just written was the wrong shape anyway.
				driftCrossing++;
			}

			d.push_back(json_spirit::Pair("crosses_floor", fCrosses));

			driftDetail.push_back(d);
		}
	}

	json_spirit::Object drift;

	// Two coverage figures, kept separate because they answer different
	// questions.  `observed` depends on OUR connections; `attested` does not.
	drift.push_back(json_spirit::Pair("total_masternodes", (int)mnSnapshotSize));
	drift.push_back(json_spirit::Pair("observed", driftObserved));
	drift.push_back(json_spirit::Pair("agree", driftAgree));
	drift.push_back(json_spirit::Pair("disagree", driftDisagree));

	// THE FLEET-VERSION ANSWER.  attested/total is the coverage of the signed
	// claims; attested_disagree is how many masternodes are advertising a
	// version that is not what they say they are running.
	drift.push_back(json_spirit::Pair("attested", driftAttested));
	drift.push_back(json_spirit::Pair("attested_disagree", driftAttestDis));
	drift.push_back(json_spirit::Pair("attested_share",
		mnSnapshotSize > 0 ? ((double)driftAttested / (double)mnSnapshotSize) : -1.0));

	// Non-zero means that many masternodes' advertised (controller-stamped)
	// version and their best observed or attested version fall on opposite
	// sides of MIN_VOTING_PROTOCOL_VERSION.  Since v2.0.0.9 (TODO 3.39) this no
	// longer changes the consensus denominator; it flags entries whose stamp
	// misstates whether the daemon can vote.
	drift.push_back(json_spirit::Pair("crosses_floor", driftCrossing));
	drift.push_back(json_spirit::Pair("detail", driftDetail));

	result.push_back(json_spirit::Pair("version_drift", drift));

	// -- masternodes (the SAFETY signal) -------------------------------------
	// v2.0.0.9 rc9 (review 1.C6): measure eligibility for the NEXT block (tip + 1),
	// the height producers (miner.cpp, rpcmining.cpp) and validators (CheckBlock)
	// pass to GetCanonicalWinnerFromQueues.  It used to measure at tip +
	// VOTE_LOOKAHEAD; eligibility only grows with height, so that over-read.
	const int measuredAt = tipHeight + 1;
	const int votingEligible = mnodeman.CountVotingEligible(measuredAt);

	json_spirit::Object mns;
	mns.push_back(json_spirit::Pair("total", mnodeman.size()));
	mns.push_back(json_spirit::Pair("enabled", mnodeman.CountEnabled()));
	mns.push_back(json_spirit::Pair("voting_eligible", votingEligible));
	mns.push_back(json_spirit::Pair("min_voting_protocol_version", MIN_VOTING_PROTOCOL_VERSION));
	mns.push_back(json_spirit::Pair("min_required_for_consensus", MIN_ENABLED_FOR_CONSENSUS));
	mns.push_back(json_spirit::Pair("meets_consensus_floor", votingEligible >= MIN_ENABLED_FOR_CONSENSUS));
	mns.push_back(json_spirit::Pair("measured_at_height", measuredAt));
	result.push_back(json_spirit::Pair("masternodes", mns));

	return result;
}

json_spirit::Value listequivocators(const json_spirit::Array& params, bool fHelp)
{
	if (fHelp || params.size() != 0)
	{
		throw std::runtime_error(
			"listequivocators\n"
			"\nReports masternodes marked as equivocators on THIS node.\n"
			"NOTE: since the v2.0.0.8 hotfix (Issue 3) nothing marks equivocators,\n"
			"so this list is ALWAYS EMPTY.  A second vote queue from the same\n"
			"masternode now simply replaces the first if newer.  Kept for\n"
			"compatibility.\n"
			"\nResult:\n"
			"[\n"
			"  {\n"
			"    \"vin\": \"txid:vout\",         (string) collateral outpoint\n"
			"    \"count\": n,                    (numeric) equivocation events in this session\n"
			"    \"last_equivocation_time\": n,   (numeric) unix time of last event\n"
			"    \"auto_clearing_available\": bool  (boolean) true if count < MAX_EQUIVOCATIONS_PER_SESSION\n"
			"  }, ...\n"
			"]\n"
		);
	}

	std::vector<CMasternodeVoteTracker::EquivocatorInfo> list = voteTracker.GetEquivocatorList();

	json_spirit::Array arr;
	for (size_t i = 0; i < list.size(); i++)
	{
		const CMasternodeVoteTracker::EquivocatorInfo &e = list[i];

		json_spirit::Object entry;
		entry.push_back(json_spirit::Pair("vin", e.voterVin.ToString()));
		entry.push_back(json_spirit::Pair("count", e.count));
		entry.push_back(json_spirit::Pair("last_equivocation_time", e.lastEquivocationTime));
		entry.push_back(json_spirit::Pair("auto_clearing_available", e.autoClearingAvailable));

		arr.push_back(entry);
	}

	return arr;
}

json_spirit::Value clearequivocator(const json_spirit::Array& params, bool fHelp)
{
	if (fHelp || params.size() != 1)
	{
		throw std::runtime_error(
			"clearequivocator \"vin\"\n"
			"\nRemoves an equivocator entry from THIS node's tracker.\n"
			"NOTE: since the v2.0.0.8 hotfix (Issue 3) nothing marks equivocators,\n"
			"so there is never an entry to clear and this always returns\n"
			"cleared = false.  Kept for compatibility.\n"
			"\nArguments:\n"
			"1. \"vin\"        (string, required) Collateral outpoint as \"txid:vout\"\n"
			"\nResult:\n"
			"{\n"
			"  \"cleared\": bool,                (boolean) true if the MN was in the equivocator map\n"
			"  \"vin\": \"...\"                  (string) the outpoint passed in\n"
			"}\n"
		);
	}

	std::string strVin = params[0].get_str();
	std::string::size_type colon = strVin.find(':');
	if (colon == std::string::npos)
	{
		throw std::runtime_error("Invalid vin format -- expected \"txid:vout\"");
	}

	std::string strTxid = strVin.substr(0, colon);
	std::string strVout = strVin.substr(colon + 1);

	uint256 hash;
	hash.SetHex(strTxid);

	unsigned int n;
	try
	{
		n = boost::lexical_cast<unsigned int>(strVout);
	}
	catch (boost::bad_lexical_cast&)
	{
		throw std::runtime_error("Invalid vout");
	}

	COutPoint outpoint(hash, n);

	bool cleared = voteTracker.ClearEquivocator(outpoint);

	json_spirit::Object obj;
	obj.push_back(json_spirit::Pair("cleared", cleared));
	obj.push_back(json_spirit::Pair("vin", outpoint.ToString()));

	return obj;
}
