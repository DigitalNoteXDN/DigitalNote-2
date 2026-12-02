/*
Notes:
	Running with -debug could leave to and from address hashes and public keys in the log.


	parameters:
		-nosmsg             Disable secure messaging (fNoSmsg)
		-debugsmsg          Show extra debug messages (fDebugSmsg)
		-smsgscanchain      Scan the block chain for public key addresses on startup


	Wallet Locked
		A copy of each incoming message is stored in bucket files ending in _wl.dat
		wl (wallet locked) bucket files are deleted if they expire, like normal buckets
		When the wallet is unlocked all the messages in wl files are scanned.


	Address Whitelist
		Owned Addresses are stored in DigitalNote::SMSG::ext_addresses vector
		Saved to smsg.ini
		Modify options using the smsglocalkeys rpc command or edit the smsg.ini file (with client closed)


	TODO:
		For buckets older than current, only need to store no. messages and hash in memory

*/
#include "compat.h"

#include <boost/lexical_cast.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/filesystem.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/thread/thread.hpp>
#include <openssl/hmac.h>
#include <openssl/sha.h>
#include <openssl/rand.h>

#if OPENSSL_VERSION_NUMBER < 0x10100000L
	#include <openssl/ecdh.h>
#endif

#include "lz4/lz4.c"
#include "txdb-leveldb.h"
#include "net.h"
#include "cblock.h"
#include "main.h"
#include "main_extern.h"
#include "init.h"
#include "cwallet.h"
#include "wallet.h"
#include "ecwrapper.h"
#include "smsg.h"
#include "smsg_const.h"
#include "smsg_extern.h"
#include "smsg_extern_signal.h"
#include "smsg/options.h"
#include "smsg/bucket.h"
#include "smsg/stored.h"
#include "smsg/db.h"
#include "smsg/securemessage.h"
#include "smsg/address.h"
#include "smsg/messagedata.h"
#include "smsg/cdigitalnoteaddress_b.h"
#include "smsg/ckeyid_b.h"
#include "smsg/crypter.h"
#include "ckey.h"
#include "hash.h"
#include "ctxout.h"
#include "ctxin.h"
#include "ctransaction.h"
#include "types/valtype.h"
#include "script.h"
#include "base58.h"
#include "cnodestination.h"
#include "ckeyid.h"
#include "cscriptid.h"
#include "cstealthaddress.h"
#include "thread.h"
#include "util.h"
#include "cblockindex.h"

namespace DigitalNote {
namespace SMSG {
// Extern
boost::thread_group								ext_thread_group;
std::atomic<bool>								ext_enabled(false);
std::map<int64_t, DigitalNote::SMSG::Bucket>	ext_buckets;
std::vector<DigitalNote::SMSG::Address>			ext_addresses;
DigitalNote::SMSG::Options						ext_options;
CCriticalSection								ext_cs;
CCriticalSection								ext_cs_db;
leveldb::DB*									ext_db = NULL;
boost::signals2::signal<void (DigitalNote::SMSG::Stored& inboxHdr)>		ext_signal_NotifyInboxChanged;
boost::signals2::signal<void (json_spirit::Object& inboxHdr)>			ext_signal_NotifyInboxChangedJson;
boost::signals2::signal<void (DigitalNote::SMSG::Stored& outboxHdr)>	ext_signal_NotifyOutboxChanged;
boost::signals2::signal<void (json_spirit::Object& outboxHdr)>			ext_signal_NotifyOutboxChangedJson;
boost::signals2::signal<void ()>										ext_signal_NotifyWalletUnlocked;

void Thread()
{
	// -- bucket management thread
	SetThreadPriority(THREAD_PRIORITY_BELOW_NORMAL);

	uint32_t nLoop = 0;
	std::vector<std::pair<int64_t, NodeId> > vTimedOutLocks;

	while (DigitalNote::SMSG::ext_enabled)
	{
		nLoop++;
		int64_t now = GetTime();
		
		if (fDebugSmsg && nLoop % SMSG_THREAD_LOG_GAP == 0) // log every SMSG_THREAD_LOG_GAP instance, is useful source of timestamps
		{
			LogPrint("smsg", "SecureMsgThread %d \n", now);
		}
		
		vTimedOutLocks.resize(0);
		
		int64_t cutoffTime = now - SMSG_RETENTION;
		
		{
			LOCK(DigitalNote::SMSG::ext_cs);
			
			std::map<int64_t, DigitalNote::SMSG::Bucket>::iterator it;
			for (it = DigitalNote::SMSG::ext_buckets.begin(); it != DigitalNote::SMSG::ext_buckets.end(); )
			{
				//if (fDebugSmsg)
				//	LogPrint("smsg", "Checking bucket %d", size %u \n", it->first, it->second.setTokens.size());
				if (it->first < cutoffTime)
				{
					if (fDebugSmsg)
					{
						LogPrint("smsg", "Removing bucket %d \n", it->first);
					}
					
					std::string fileName = boost::lexical_cast<std::string>(it->first);

					boost::filesystem::path fullPath = GetDataDir() / "smsgStore" / (fileName + "_01.dat");
					
					if (boost::filesystem::exists(fullPath))
					{
						try
						{
							boost::filesystem::remove(fullPath);
						}
						catch (const boost::filesystem::filesystem_error& ex)
						{
							LogPrint("smsg", "Error removing bucket file %s.\n", ex.what());
						}
					}
					else
					{
						LogPrint("smsg", "Path %s does not exist \n", fullPath.string().c_str());
					}
					
					// -- look for a wl file, it stores incoming messages when wallet is locked
					fullPath = GetDataDir() / "smsgStore" / (fileName + "_01_wl.dat");
					if (boost::filesystem::exists(fullPath))
					{
						try
						{
							boost::filesystem::remove(fullPath);
						}
						catch (const boost::filesystem::filesystem_error& ex)
						{
							LogPrint("smsg", "Error removing wallet locked file %s.\n", ex.what());
						}
					}

					DigitalNote::SMSG::ext_buckets.erase(it++);
				}
				else
				{
					if (it->second.nLockCount > 0) // -- tick down nLockCount, so will eventually expire if peer never sends data
					{
						it->second.nLockCount--;

						if (it->second.nLockCount == 0) // lock timed out
						{
							vTimedOutLocks.push_back(std::make_pair(it->first, it->second.nLockPeerId)); // cs_vNodes

							it->second.nLockPeerId = 0;
						}
					}
					
					++it;
				}
			}
		}
		
		for (std::vector<std::pair<int64_t, NodeId> >::iterator it(vTimedOutLocks.begin()); it != vTimedOutLocks.end(); it++)
		{
			NodeId nPeerId = it->second;
			uint32_t fExists = 0;

			if (fDebugSmsg)
			{
				LogPrint("smsg", "Lock on bucket %d for peer %d timed out.\n", it->first, nPeerId);
			}
			
			// -- look through the nodes for the peer that locked this bucket
			{
				LOCK(cs_vNodes);
				
				for(CNode* pnode : vNodes)
				{
					if (pnode->id != nPeerId)
					{
						continue;
					}
					
					fExists = 1; //found in vNodes

					// v2.0.0.9 rc9 (review 1.3): take cs_vSend BEFORE cs_smsg_net.  The
					// message thread holds cs_vSend and then takes cs_smsg_net (SendData),
					// so the old order here (cs_smsg_net, then cs_vSend inside PushMessage)
					// could deadlock all networking.  Same order as Disable().
					LOCK2(pnode->cs_vSend, pnode->smsgData.cs_smsg_net);

					int64_t ignoreUntil = GetTime() + SMSG_TIME_IGNORE;
					pnode->smsgData.ignoreUntil = ignoreUntil;
					
					// -- alert peer that they are being ignored
					std::vector<uint8_t> vchData;
					vchData.resize(8);
					memcpy(&vchData[0], &ignoreUntil, 8);
					pnode->PushMessage("smsgIgnore", vchData);

					if (fDebugSmsg)
					{
						LogPrint("smsg", "This node will ignore peer %d until %d.\n", nPeerId, ignoreUntil);
					}
					
					break;
				}
			}

			if(fDebugSmsg)
			{
				LogPrint("smsg", "smsg: ignoring - looked peer %d, status on search %u\n", nPeerId, fExists);
			}
		}
		
		MilliSleep(SMSG_THREAD_DELAY * 1000); //  // check every SMSG_THREAD_DELAY seconds
	}
}

void Thread_Pow()
{
	// -- proof of work thread
	int rv;
	DigitalNote::SMSG::Stored smsgStored;
	std::string sPrefix("qm");
	uint8_t chKey[18];

	while (DigitalNote::SMSG::ext_enabled)
	{
		// -- sleep at end, then DigitalNote::SMSG::ext_enabled is tested on wake
		DigitalNote::SMSG::DB dbOutbox;
		leveldb::Iterator* it;
		
		{
			LOCK(DigitalNote::SMSG::ext_cs_db);

			if (!dbOutbox.Open("cr+"))
			{
				continue;
			}
			
			// -- fifo (smallest key first)
			it = dbOutbox.pdb->NewIterator(leveldb::ReadOptions());
		}
		// -- break up lock, DigitalNote::SMSG::SetHash will take long

		for (;;)
		{
			{
				LOCK(DigitalNote::SMSG::ext_cs_db);
				
				if (!dbOutbox.NextSmesg(it, sPrefix, chKey, smsgStored))
				{
					break;
				}
			}

			uint8_t* pHeader = &smsgStored.vchMessage[0];
			uint8_t* pPayload = &smsgStored.vchMessage[SMSG_HDR_LEN];
			DigitalNote::SMSG::SecureMessage* psmsg = (DigitalNote::SMSG::SecureMessage*) pHeader;

			// -- do proof of work
			rv = DigitalNote::SMSG::SetHash(pHeader, pPayload, psmsg->nPayload);
			
			if (rv == 2)
			{
				break; // leave message in db, if terminated due to shutdown
			}
			
			// -- message is removed here, no matter what
			{
				LOCK(DigitalNote::SMSG::ext_cs_db);
				
				dbOutbox.EraseSmesg(chKey);
			}
			
			if (rv != 0)
			{
				LogPrint("smsg", "SecMsgPow: Could not get proof of work hash, message removed.\n");
				
				continue;
			}

			// -- add to message store
			{
				LOCK(DigitalNote::SMSG::ext_cs);
				
				if (DigitalNote::SMSG::Store(pHeader, pPayload, psmsg->nPayload, true) != 0)
				{
					LogPrint("smsg", "SecMsgPow: Could not place message in buckets, message removed.\n");
					
					continue;
				}
			}

			// -- test if message was sent to self
			if (DigitalNote::SMSG::ScanMessage(pHeader, pPayload, psmsg->nPayload, true) != 0)
			{
				// message recipient is not this node (or failed)
			}
		}

		{
			// v2.0.0.9: the iterator belongs to the database, so free it
			// under ext_cs_db like every other use of it (was ext_cs).
			LOCK(DigitalNote::SMSG::ext_cs_db);
			
			delete it;
		}

		// -- shutdown thread waits 5 seconds, this should be less
		MilliSleep(2000); // seconds
	}
}

static int _InsertAddress(CKeyID& hashKey, CPubKey& pubKey, DigitalNote::SMSG::DB& addrpkdb)
{
	/* insert key hash and public key to addressdb

		should have LOCK(DigitalNote::SMSG::ext_cs) where db is opened

		returns
			0 success
			1 error
			4 address is already in db
	*/


	if (addrpkdb.ExistsPK(hashKey))
	{
		//LogPrint("smsg", "DB already contains public key for address.\n");
		CPubKey cpkCheck;
		
		if (!addrpkdb.ReadPK(hashKey, cpkCheck))
		{
			LogPrint("smsg", "addrpkdb.Read failed.\n");
		}
		else
		{
			if (cpkCheck != pubKey)
			{
				LogPrint("smsg", "DB already contains existing public key that does not match .\n");
			}
		}
		
		return 4;
	}

	if (!addrpkdb.WritePK(hashKey, pubKey))
	{
		LogPrint("smsg", "Write pair failed.\n");
		
		return 1;
	}

	return 0;
}

static bool _ScanBlock(CBlock& block, CTxDB& txdb, DigitalNote::SMSG::DB& addrpkdb,
		uint32_t& nTransactions, uint32_t& nElements, uint32_t& nPubkeys, uint32_t& nDuplicates)
{
	AssertLockHeld(DigitalNote::SMSG::ext_cs_db);

	valtype vch;
	opcodetype opcode;

	// -- only scan inputs of standard txns and coinstakes
	for(CTransaction& tx : block.vtx)
	{
		std::string sReason;
		
		// - harvest public keys from coinstake txns
		if (tx.IsCoinStake())
		{
			const CTxOut& txout = tx.vout[1];
			CScript::const_iterator pc = txout.scriptPubKey.begin();
			
			while (pc < txout.scriptPubKey.end())
			{
				if (!txout.scriptPubKey.GetOp(pc, opcode, vch))
				{
					break;
				}
				
				if (vch.size() == 33) // pubkey
				{
					CPubKey pubKey(vch);
					
					if (!pubKey.IsValid() || !pubKey.IsCompressed())
					{
						LogPrint("smsg", "Public key is invalid %s.\n", HexStr(pubKey).c_str());
						
						continue;
					}
					
					CKeyID addrKey = pubKey.GetID();
					
					switch (DigitalNote::SMSG::_InsertAddress(addrKey, pubKey, addrpkdb))
					{
						case 0:
							nPubkeys++;
						break; // added key
						
						case 4:
							nDuplicates++;
						break; // duplicate key
					}
					
					break;
				}
			}
			
			nElements++;
		}
		else if (IsStandardTx(tx, sReason))
		{
			for (uint32_t i = 0; i < tx.vin.size(); i++)
			{
				CScript *script = &tx.vin[i].scriptSig;
				CScript::const_iterator pc = script->begin();
				CScript::const_iterator pend = script->end();

				uint256 prevoutHash;
				CKey key;

				while (pc < pend)
				{
					if (!script->GetOp(pc, opcode, vch))
					{
						break;
					}
					
					// - opcode is the length of the following data, compressed public key is always 33
					if (opcode == 33)
					{
						CPubKey pubKey(vch);
						
						if (!pubKey.IsValid() || !pubKey.IsCompressed())
						{
							LogPrint("smsg", "Public key is invalid %s.\n", HexStr(pubKey).c_str());
							
							continue;
						}
						
						CKeyID addrKey = pubKey.GetID();
						switch (DigitalNote::SMSG::_InsertAddress(addrKey, pubKey, addrpkdb))
						{
							case 0:
								nPubkeys++;
							break;      // added key
							
							case 4:
								nDuplicates++;
							break;   // duplicate key
						}
						
						break;
					}

					//LogPrint("smsg", "opcode %d, %s, value %s.\n", opcode, GetOpName(opcode), ValueString(vch).c_str());
				}
				
				nElements++;
			}
		}
		
		nTransactions++;

		if (nTransactions % 10000 == 0) // for ScanChainForPublicKeys
		{
			LogPrint("smsg", "Scanning transaction no. %u.\n", nTransactions);
		}
	}

	return true;
}

int BuildBucketSet()
{
	/*
		Build the bucket set by scanning the files in the smsgStore dir.

		DigitalNote::SMSG::ext_buckets should be empty
	*/
	if (fDebugSmsg)
	{
		LogPrint("smsg", "DigitalNote::SMSG::BuildBucketSet()\n");
	}

	int64_t  now = GetTime();
	uint32_t nFiles = 0;
	uint32_t nMessages = 0;

	boost::filesystem::path pathSmsgDir = GetDataDir() / "smsgStore";
	boost::filesystem::directory_iterator itend;

	if (!boost::filesystem::exists(pathSmsgDir) || !boost::filesystem::is_directory(pathSmsgDir))
	{
		LogPrint("smsg", "Message store directory does not exist.\n");
		
		return 0; // not an error
	}


	for (boost::filesystem::directory_iterator itd(pathSmsgDir) ; itd != itend ; ++itd)
	{
		if (!boost::filesystem::is_regular_file(itd->status()))
		{
			continue;
		}
		
		std::string fileType = (*itd).path().extension().string();

		if (fileType.compare(".dat") != 0)
		{
			continue;
		}
		
		std::string fileName = (*itd).path().filename().string();
		
		if (fDebugSmsg)
		{
			LogPrint("smsg", "Processing file: %s.\n", fileName.c_str());
		}
		
		nFiles++;

		// TODO files must be split if > 2GB
		// time_noFile.dat
		size_t sep = fileName.find_first_of("_");
		if (sep == std::string::npos)
		{
			continue;
		}
		
		std::string stime = fileName.substr(0, sep);
		int64_t fileTime = boost::lexical_cast<int64_t>(stime);

		if (fileTime < now - SMSG_RETENTION)
		{
			LogPrint("smsg", "Dropping file %s, expired.\n", fileName.c_str());
			
			try
			{
				boost::filesystem::remove((*itd).path());
			}
			catch (const boost::filesystem::filesystem_error& ex)
			{
				LogPrint("smsg", "Error removing bucket file %s, %s.\n", fileName.c_str(), ex.what());
			}
			
			continue;
		}

		if (boost::algorithm::ends_with(fileName, "_wl.dat"))
		{
			if (fDebugSmsg)
			{
				LogPrint("smsg", "Skipping wallet locked file: %s.\n", fileName.c_str());
			}
			
			continue;
		}

		size_t nTokenSetSize = 0;
		SecureMessage smsg;
		
		{
			LOCK(DigitalNote::SMSG::ext_cs);
			
			std::set<DigitalNote::SMSG::Token>& tokenSet = DigitalNote::SMSG::ext_buckets[fileTime].setTokens;	
			FILE *fp;

			if (!(fp = fopen((*itd).path().string().c_str(), "rb")))
			{
				LogPrint("smsg", "Error opening file: %s\n", strerror(errno));
				
				continue;
			}

			for (;;)
			{
				long int ofs = ftell(fp);
				DigitalNote::SMSG::Token token;
				token.offset = ofs;
				errno = 0;
				
				if (fread(&smsg.hash[0], sizeof(uint8_t), SMSG_HDR_LEN, fp) != (size_t)SMSG_HDR_LEN)
				{
					if (errno != 0)
					{
						LogPrint("smsg", "fread header failed: %s\n", strerror(errno));
					}
					else
					{
						//LogPrint("smsg", "End of file.\n");
					}
					
					break;
				}
				
				token.timestamp = smsg.timestamp;

				if (smsg.nPayload < 8)
				{
					continue;
				}
				
				if (fread(token.sample, sizeof(uint8_t), 8, fp) != 8)
				{
					LogPrint("smsg", "fread data failed: %s\n", strerror(errno));
					
					break;
				}

				if (fseek(fp, smsg.nPayload-8, SEEK_CUR) != 0)
				{
					LogPrint("smsg", "fseek, strerror: %s.\n", strerror(errno));
					
					break;
				}

				tokenSet.insert(token);
			}

			fclose(fp);
			
			DigitalNote::SMSG::ext_buckets[fileTime].hashBucket();
			
			nTokenSetSize = tokenSet.size();
		} // LOCK(DigitalNote::SMSG::ext_cs);
		
		nMessages += nTokenSetSize;
		
		if (fDebugSmsg)
		{
			LogPrint("smsg", "Bucket %d contains %u messages.\n", fileTime, nTokenSetSize);
		}
	}

	LogPrint("smsg", "Processed %u files, loaded %u buckets containing %u messages.\n", nFiles, DigitalNote::SMSG::ext_buckets.size(), nMessages);

	return 0;
}

int AddWalletAddresses()
{
	if (fDebugSmsg)
	{
		LogPrint("smsg", "DigitalNote::SMSG::AddWalletAddresses()\n");
	}

	// v2.0.0.9 rc12: no wallet (-disablewallet), nothing to add
	if (!pwalletMain)
	{
		return 1;
	}

	std::string sAnonPrefix("ao ");
	uint32_t nAdded = 0;

	for(const pairAddressBook_t& entry : pwalletMain->mapAddressBook)
	{
		if (!IsMine(*pwalletMain, entry.first))
		{
			continue;
		}
		
		// -- skip addresses for anon outputs
		if (entry.second.compare(0, sAnonPrefix.length(), sAnonPrefix) == 0)
		{
			continue;
		}
		
		// TODO: skip addresses for stealth transactions
		
		CDigitalNoteAddress coinAddress(entry.first);
		if (!coinAddress.IsValid())
		{
			continue;
		}
		
		std::string address;
		std::string strPublicKey;
		address = coinAddress.ToString();

		bool fExists = 0;
		
		for (std::vector<DigitalNote::SMSG::Address>::iterator it = DigitalNote::SMSG::ext_addresses.begin(); it != DigitalNote::SMSG::ext_addresses.end(); ++it)
		{
			if (address != it->sAddress)
			{
				continue;
			}
			
			fExists = 1;
			
			break;
		}

		if (fExists)
		{
			continue;
		}
		
		bool recvEnabled = 1;
		bool recvAnon = 1;

		DigitalNote::SMSG::ext_addresses.push_back(DigitalNote::SMSG::Address(address, recvEnabled, recvAnon));
		
		nAdded++;
	}

	if (fDebugSmsg)
	{
		LogPrint("smsg", "Added %u addresses to whitelist.\n", nAdded);
	}

	return 0;
}

int ReadIni()
{
	if (!DigitalNote::SMSG::ext_enabled)
	{
		return false;
	}

	if (fDebugSmsg)
	{
		LogPrint("smsg", "DigitalNote::SMSG::ReadIni()\n");
	}

	boost::filesystem::path fullpath = GetDataDir() / "smsg.ini";


	FILE *fp;
	errno = 0;
	if (!(fp = fopen(fullpath.string().c_str(), "r")))
	{
		LogPrint("smsg", "Error opening file: %s\n", strerror(errno));
		
		return 1;
	}

	char cLine[512];
	char *pName, *pValue;
	char cAddress[64];
	int addrRecv, addrRecvAnon;

	while (fgets(cLine, 512, fp))
	{
		cLine[strcspn(cLine, "\n")] = '\0';
		cLine[strcspn(cLine, "\r")] = '\0';
		cLine[511] = '\0'; // for safety

		// -- check that line contains a name value pair and is not a comment, or section header
		if (cLine[0] == '#' || cLine[0] == '[' || strcspn(cLine, "=") < 1)
		{
			continue;
		}
		
		if (!(pName = strtok(cLine, "=")) || !(pValue = strtok(NULL, "=")))
		{
			continue;
		}
		
		if (strcmp(pName, "newAddressRecv") == 0)
		{
			DigitalNote::SMSG::ext_options.fNewAddressRecv = (strcmp(pValue, "true") == 0) ? true : false;
		}
		else if (strcmp(pName, "newAddressAnon") == 0)
		{
			DigitalNote::SMSG::ext_options.fNewAddressAnon = (strcmp(pValue, "true") == 0) ? true : false;
		}
		else if (strcmp(pName, "scanIncoming") == 0)
		{
			DigitalNote::SMSG::ext_options.fScanIncoming = (strcmp(pValue, "true") == 0) ? true : false;
		}
		else if (strcmp(pName, "key") == 0)
		{
			int rv = sscanf(pValue, "%64[^|]|%d|%d", cAddress, &addrRecv, &addrRecvAnon);
			
			if (rv == 3)
			{
				DigitalNote::SMSG::ext_addresses.push_back(DigitalNote::SMSG::Address(std::string(cAddress), addrRecv, addrRecvAnon));
			}
			else
			{
				LogPrint("smsg", "Could not parse key line %s, rv %d.\n", pValue, rv);
			}
		}
		else
		{
			LogPrint("smsg", "Unknown setting name: '%s'.", pName);
		}
	}

	LogPrint("smsg", "Loaded %u addresses.\n", DigitalNote::SMSG::ext_addresses.size());

	fclose(fp);

	return 0;
}

int WriteIni()
{
	if (!DigitalNote::SMSG::ext_enabled)
	{
		return false;
	}

	if (fDebugSmsg)
	{
		LogPrint("smsg", "DigitalNote::SMSG::WriteIni()\n");
	}

	boost::filesystem::path fullpath = GetDataDir() / "smsg.ini~";
	FILE *fp;
	errno = 0;
	
	if (!(fp = fopen(fullpath.string().c_str(), "w")))
	{
		LogPrint("smsg", "Error opening file: %s\n", strerror(errno));
		
		return 1;
	}

	if (fwrite("[Options]\n", sizeof(char), 10, fp) != 10)
	{
		LogPrint("smsg", "fwrite error: %s\n", strerror(errno));
		
		fclose(fp);
		
		return false;
	}

	if (fprintf(fp, "newAddressRecv=%s\n", DigitalNote::SMSG::ext_options.fNewAddressRecv ? "true" : "false") < 0
		|| fprintf(fp, "newAddressAnon=%s\n", DigitalNote::SMSG::ext_options.fNewAddressAnon ? "true" : "false") < 0
		|| fprintf(fp, "scanIncoming=%s\n", DigitalNote::SMSG::ext_options.fScanIncoming ? "true" : "false") < 0)
	{
		LogPrint("smsg", "fprintf error: %s\n", strerror(errno));
		
		fclose(fp);
		
		return false;
	}

	if (fwrite("\n[Keys]\n", sizeof(char), 8, fp) != 8)
	{
		LogPrint("smsg", "fwrite error: %s\n", strerror(errno));
		
		fclose(fp);
		
		return false;
	}
	
	for (std::vector<DigitalNote::SMSG::Address>::iterator it = DigitalNote::SMSG::ext_addresses.begin(); it != DigitalNote::SMSG::ext_addresses.end(); ++it)
	{
		errno = 0;
		
		if (fprintf(fp, "key=%s|%d|%d\n", it->sAddress.c_str(), it->fReceiveEnabled, it->fReceiveAnon) < 0)
		{
			LogPrint("smsg", "fprintf error: %s\n", strerror(errno));
			
			continue;
		}
	}
	
	fclose(fp);
	
	try
	{
		boost::filesystem::path finalpath = GetDataDir() / "smsg.ini";
		boost::filesystem::rename(fullpath, finalpath);
	}
	catch (const boost::filesystem::filesystem_error& ex)
	{
		LogPrint("smsg", "Error renaming file %s, %s.\n", fullpath.string().c_str(), ex.what());
	}
	
	return 0;
}

/** called from AppInit2() in init.cpp at Step 10.5.
 *
 *  HOTFIX (v2.0.0.8.1 apple-silicon): Start() no longer spawns the
 *  SMSG worker threads.  It only performs the SMSG-state setup
 *  (ext_enabled flag, ext_buckets population, optional chain scan)
 *  that incoming network smsg messages need to be handled correctly.
 *  Worker thread creation moved to StartThreads(), called from
 *  AppInit2's end-of-init block so it cannot race with concurrent
 *  startup work in AppInit2.  Rationale: see the comment at the
 *  StartThreads() call in init.cpp and above MilliSleep() in util.cpp
 *  (HOTFIX-NOTES.md is not in this repository).
 */
bool Start(bool fDontStart, bool fScanChain)
{
	if (fDontStart)
	{
		LogPrint("smsg", "Secure messaging not started.\n");
		
		return false;
	}

	// v2.0.0.9 rc12: secure messaging needs the wallet (none with -disablewallet)
	if (!pwalletMain)
	{
		LogPrintf("Secure messaging not started: no wallet.\n");
		
		return false;
	}

	LogPrint("smsg", "Secure messaging starting.\n");

	DigitalNote::SMSG::ext_enabled = true;

	if (DigitalNote::SMSG::ReadIni() != 0)
	{
		LogPrint("smsg", "Failed to read smsg.ini\n");
	}

	if (DigitalNote::SMSG::AddWalletAddresses() != 0)
	{
		LogPrint("smsg", "Failed to load addresses from wallet.\n");
	}

	if (fScanChain)
	{
		DigitalNote::SMSG::ScanBlockChain();
	}

	if (DigitalNote::SMSG::BuildBucketSet() != 0)
	{
		LogPrint("smsg", "SecureMsg could not load bucket sets, secure messaging disabled.\n");
		
		DigitalNote::SMSG::ext_enabled = false;
		
		return false;
	}

	// Worker threads are spawned later via StartThreads(), called
	// from AppInit2 at the END of initialisation rather than here.

	return true;
}

/** called from AppInit2() in init.cpp at the end of initialisation.
 *
 *  HOTFIX (v2.0.0.8.1 apple-silicon): creates the SMSG worker threads
 *  (Thread and Thread_Pow).  Splitting this out of Start() lets the
 *  caller defer thread creation until AppInit2 is fully done, which
 *  matches the established pattern in this codebase (compare
 *  fWalletLoadComplete / GUI poll guards) and prevents the
 *  Apple-Silicon-specific crash described at the StartThreads() call in
 *  init.cpp.
 */
bool StartThreads()
{
	if (!DigitalNote::SMSG::ext_enabled)
	{
		// Start() either wasn't called, or it failed (e.g.
		// BuildBucketSet failure already disabled SMSG).  Nothing
		// to do.
		return false;
	}

	LogPrint("smsg", "Secure messaging starting worker threads.\n");

	DigitalNote::SMSG::ext_thread_group.create_thread(
		boost::bind(
			&TraceThread<void (*)()>,
			"smsg",
			&DigitalNote::SMSG::Thread
		)
	);
	
	DigitalNote::SMSG::ext_thread_group.create_thread(
		boost::bind(
			&TraceThread<void (*)()>,
			"smsg-pow",
			&DigitalNote::SMSG::Thread_Pow
		)
	);

	return true;
}

bool Shutdown()
{
	if (!DigitalNote::SMSG::ext_enabled)
	{
		return false;
	}

	LogPrint("smsg", "Stopping secure messaging.\n");

	if (DigitalNote::SMSG::WriteIni() != 0)
	{
		LogPrint("smsg", "Failed to save smsg.ini\n");
	}

	DigitalNote::SMSG::ext_enabled = false;

	DigitalNote::SMSG::ext_thread_group.interrupt_all();
	DigitalNote::SMSG::ext_thread_group.join_all();

	if (DigitalNote::SMSG::ext_db)
	{
		LOCK(DigitalNote::SMSG::ext_cs_db);
		
		delete DigitalNote::SMSG::ext_db;
		
		DigitalNote::SMSG::ext_db = NULL;
	}

	return true;
}

bool Enable()
{
	// -- start secure messaging at runtime
	if (DigitalNote::SMSG::ext_enabled)
	{
		LogPrint("smsg", "DigitalNote::SMSG::Enable: secure messaging is already enabled.\n");
		
		return false;
	}

	// v2.0.0.9 rc12: secure messaging needs the wallet (none with -disablewallet)
	if (!pwalletMain)
	{
		LogPrintf("DigitalNote::SMSG::Enable: no wallet, secure messaging not enabled.\n");
		
		return false;
	}

	{
		LOCK(DigitalNote::SMSG::ext_cs);
		
		DigitalNote::SMSG::ext_enabled = true;
		DigitalNote::SMSG::ext_addresses.clear(); // should be empty already
		
		if (DigitalNote::SMSG::ReadIni() != 0)
		{
			LogPrint("smsg", "Failed to read smsg.ini\n");
		}
		
		if (DigitalNote::SMSG::AddWalletAddresses() != 0)
		{
			LogPrint("smsg", "Failed to load addresses from wallet.\n");
		}
		
		DigitalNote::SMSG::ext_buckets.clear(); // should be empty already

		if (DigitalNote::SMSG::BuildBucketSet() != 0)
		{
			LogPrint("smsg", "DigitalNote::SMSG::Enable: could not load bucket sets, secure messaging disabled.\n");
			
			DigitalNote::SMSG::ext_enabled = false;
			
			return false;
		}
	}

	// -- start threads
	DigitalNote::SMSG::ext_thread_group.create_thread(
		boost::bind(
			&TraceThread<void (*)()>,
			"smsg",
			&DigitalNote::SMSG::Thread
		)
	);
	
	DigitalNote::SMSG::ext_thread_group.create_thread(
		boost::bind(
			&TraceThread<void (*)()>,
			"smsg-pow",
			&DigitalNote::SMSG::Thread_Pow
		)
	);

	/*
	if (!NewThread(DigitalNote::SMSG::Thread, NULL) || !NewThread(DigitalNote::SMSG::Thread_Pow, NULL))
	{
		LogPrint("smsg", "DigitalNote::SMSG::Enable could not start threads, secure messaging disabled.\n");
		
		DigitalNote::SMSG::ext_enabled = false;
		
		return false;
	}
	*/
	
	// -- ping each peer, don't know which have messaging enabled
	{
		LOCK(cs_vNodes);
		
		for(CNode* pnode : vNodes)
		{
			pnode->PushMessage("smsgPing");
			pnode->PushMessage("smsgPong"); // Send pong as have missed initial ping sent by peer when it connected
		}
	}
	
	LogPrint("smsg", "Secure messaging enabled.\n");
	
	return true;
}

bool Disable()
{
	// -- stop secure messaging at runtime
	if (!DigitalNote::SMSG::ext_enabled)
	{
		LogPrint("smsg", "DigitalNote::SMSG::Disable: secure messaging is already disabled.\n");
		
		return false;
	}

	// v2.0.0.9: stop and join the worker threads BEFORE taking ext_cs.
	//
	// Thread() and Thread_Pow() both take ext_cs to finish a pass
	// (bucket sweep; Store() after proof-of-work).  Joining them while
	// holding ext_cs deadlocked: a worker blocked on ext_cs can never
	// exit (a mutex wait is not a boost interruption point), so
	// join_all() waited forever.  It hung every time smsgdisable ran
	// during a send's proof-of-work, and the stuck RPC worker then
	// also hung shutdown (StopRPCThreads joins it).
	//
	// Safe to join here: the workers never take cs_main or cs_wallet,
	// which the RPC dispatcher holds around this call (smsgdisable is
	// not threadSafe).  The same dispatcher locks also serialise
	// Enable() and Disable(), so neither can run in the gap between
	// the join and the clean-up below.
	DigitalNote::SMSG::ext_enabled = false;
	
	DigitalNote::SMSG::ext_thread_group.interrupt_all();
	DigitalNote::SMSG::ext_thread_group.join_all();
	
	{
		LOCK(DigitalNote::SMSG::ext_cs);
		
		// -- clear DigitalNote::SMSG::ext_buckets
		std::map<int64_t, DigitalNote::SMSG::Bucket>::iterator it;
		for (it = DigitalNote::SMSG::ext_buckets.begin(); it != DigitalNote::SMSG::ext_buckets.end(); ++it)
		{
			it->second.setTokens.clear();
		}
		
		DigitalNote::SMSG::ext_buckets.clear();
		DigitalNote::SMSG::ext_addresses.clear();
	}

	// -- tell each smsg enabled peer that this node is disabling
	{
		LOCK(cs_vNodes);
		
		for(CNode* pnode : vNodes)
		{
			if (!pnode->smsgData.fEnabled)
			{
				continue;
			}
			
			LOCK2(pnode->cs_vSend, pnode->smsgData.cs_smsg_net);
			
			pnode->PushMessage("smsgDisabled");
			pnode->smsgData.fEnabled = false;
		}
	}

	if (DigitalNote::SMSG::WriteIni() != 0)
	{
		LogPrint("smsg", "Failed to save smsg.ini\n");
	}
	
	// -- allow time for threads to stop
	MilliSleep(3000); // seconds
	// TODO be certain that threads have stopped

	if (DigitalNote::SMSG::ext_db)
	{
		LOCK(DigitalNote::SMSG::ext_cs_db);
		
		delete DigitalNote::SMSG::ext_db;
		
		DigitalNote::SMSG::ext_db = NULL;
	}
	
	LogPrint("smsg", "Secure messaging disabled.\n");
	
	return true;
};

bool ReceiveData(CNode* pfrom, const std::string &strCommand, CDataStream& vRecv)
{
	/*
		Called from ProcessMessage
		Runs in ThreadMessageHandler2
	*/
	if (fDebugSmsg)
	{
		LogPrint("smsg", "DigitalNote::SMSG::ReceiveData() %s %s.\n", pfrom->addrName.c_str(), strCommand.c_str());
	}

	if (strCommand == "smsgInv")
	{
		std::vector<uint8_t> vchData;
		
		vRecv >> vchData;

		if (vchData.size() < 4)
		{
			Misbehaving(pfrom->GetId(), 1);
			
			return false; // not enough data received to be a valid smsgInv
		}

		int64_t now = GetTime();
		
		{
			LOCK(pfrom->smsgData.cs_smsg_net);
				
			if (now < pfrom->smsgData.ignoreUntil)
			{
				if (fDebugSmsg)
				{
					LogPrint("smsg", "Node is ignoring peer %d until %d.\n", pfrom->id, pfrom->smsgData.ignoreUntil);
				}
				
				return false;
			}
		}
		
		uint32_t nBuckets;
		
		{
			// v2.0.0.9: read the bucket count under ext_cs (was unlocked).
			LOCK(DigitalNote::SMSG::ext_cs);
			
			nBuckets = DigitalNote::SMSG::ext_buckets.size();
		}
		
		uint32_t nLocked = 0; // no. of locked buckets on this node
		uint32_t nInvBuckets; // no. of bucket headers sent by peer in smsgInv
		
		memcpy(&nInvBuckets, &vchData[0], 4);
		
		if (fDebugSmsg)
		{
			LogPrint("smsg", "Remote node sent %d bucket headers, this has %d.\n", nInvBuckets, nBuckets);
		}
		
		// -- Check no of buckets:
		if (nInvBuckets > (SMSG_RETENTION / SMSG_BUCKET_LEN) + 1) // +1 for some leeway
		{
			LogPrint("smsg", "Peer sent more bucket headers than possible %u, %u.\n", nInvBuckets, (SMSG_RETENTION / SMSG_BUCKET_LEN));
			
			Misbehaving(pfrom->GetId(), 1);
			
			return false;
		}

		if (vchData.size() < 4 + nInvBuckets*16)
		{
			LogPrint("smsg", "Remote node did not send enough data.\n");
			
			Misbehaving(pfrom->GetId(), 1);
			
			return false;
		}

		std::vector<uint8_t> vchDataOut;
		
		vchDataOut.reserve(4 + 8 * nInvBuckets); // reserve max possible size
		vchDataOut.resize(4);
		
		uint32_t nShowBuckets = 0;
		uint8_t *p = &vchData[4];
		
		for (uint32_t i = 0; i < nInvBuckets; ++i)
		{
			int64_t time;
			uint32_t ncontent, hash;
			memcpy(&time, p, 8);
			memcpy(&ncontent, p+8, 4);
			memcpy(&hash, p+12, 4);

			p += 16;

			// Check time valid:
			if (time < now - SMSG_RETENTION)
			{
				if (fDebugSmsg)
				{
					LogPrint("smsg", "Not interested in peer bucket %d, has expired.\n", time);
				}
				
				if (time < now - SMSG_RETENTION - SMSG_TIME_LEEWAY)
				{
					Misbehaving(pfrom->GetId(), 1);
				}
				
				continue;
			}
			
			if (time > now + SMSG_TIME_LEEWAY)
			{
				if (fDebugSmsg)
				{
					LogPrint("smsg", "Not interested in peer bucket %d, in the future.\n", time);
				}
			
				Misbehaving(pfrom->GetId(), 1);
				
				continue;
			}

			if (ncontent < 1)
			{
				if (fDebugSmsg)
				{
					LogPrint("smsg", "Peer sent empty bucket, ignore %d %u %u.\n", time, ncontent, hash);
				}
				
				continue;
			}

			{
				LOCK(DigitalNote::SMSG::ext_cs);
				
				// v2.0.0.9: this debug lookup used to run BEFORE taking
				// ext_cs, and used operator[], which inserts a missing
				// bucket.  That modified ext_buckets while Thread() could
				// be erasing from it under ext_cs (heap corruption risk).
				// fDebugSmsg is on whenever any -debug category is set, so
				// this was not limited to -debug=smsg.  Now done under the
				// lock with find(), which never inserts.
				if (fDebugSmsg)
				{
					std::map<int64_t, DigitalNote::SMSG::Bucket>::const_iterator itDbg =
						DigitalNote::SMSG::ext_buckets.find(time);
					
					LogPrint("smsg", "peer bucket %d %u %u.\n", time, ncontent, hash);
					LogPrint("smsg", "this bucket %d %u %u.\n", time,
						itDbg != DigitalNote::SMSG::ext_buckets.end() ? itDbg->second.setTokens.size() : 0,
						itDbg != DigitalNote::SMSG::ext_buckets.end() ? itDbg->second.hash : 0
					);
				}
				
				if (DigitalNote::SMSG::ext_buckets[time].nLockCount > 0)
				{
					if (fDebugSmsg)
					{
						LogPrint(
							"smsg",
							"Bucket is locked %u, waiting for peer %u to send data.\n",
							DigitalNote::SMSG::ext_buckets[time].nLockCount,
							DigitalNote::SMSG::ext_buckets[time].nLockPeerId
						);
					}
					
					nLocked++;
					
					continue;
				}

				// if this node has more than the peer node, peer node will pull from this
				//	if then peer node has more this node will pull fom peer
				if (DigitalNote::SMSG::ext_buckets[time].setTokens.size() < ncontent
					|| (DigitalNote::SMSG::ext_buckets[time].setTokens.size() == ncontent
						&& DigitalNote::SMSG::ext_buckets[time].hash != hash)) // if same amount in buckets check hash
				{
					if (fDebugSmsg)
					{
						LogPrint("smsg", "Requesting contents of bucket %d.\n", time);
					}
					
					uint32_t sz = vchDataOut.size();
					vchDataOut.resize(sz + 8);
					memcpy(&vchDataOut[sz], &time, 8);

					nShowBuckets++;
				}
			}
		}

		// TODO: should include hash?
		memcpy(&vchDataOut[0], &nShowBuckets, 4);
		
		if (vchDataOut.size() > 4)
		{
			pfrom->PushMessage("smsgShow", vchDataOut);
		}
		else if (nLocked < 1) // Don't report buckets as matched if any are locked
		{
			// peer has no buckets we want, don't send them again until something changes
			// peer will still request buckets from this node if needed (< ncontent)
			vchDataOut.resize(8);
			
			memcpy(&vchDataOut[0], &now, 8);
			
			pfrom->PushMessage("smsgMatch", vchDataOut);
			
			if (fDebugSmsg)
			{
				LogPrint("smsg", "Sending smsgMatch, %d.\n", now);
			}
		}
	}
	else if (strCommand == "smsgShow")
	{
		std::vector<uint8_t> vchData;
		
		vRecv >> vchData;

		if (vchData.size() < 4)
		{
			return false;
		}
		
		uint32_t nBuckets;
		
		memcpy(&nBuckets, &vchData[0], 4);

		// v2.0.0.9 rc9 (review 4.1): the old check `size < 4 + nBuckets * 8` was
		// computed in 32 bits and wrapped (nBuckets = 0x20000000 -> 0), letting a
		// 4-byte payload drive an out-of-bounds read loop.  Divide instead.
		if (nBuckets > (vchData.size() - 4) / 8)
		{
			return false;
		}
		
		// v2.0.0.9 rc12: at most one entry per bucket in the retention window,
		// the same limit smsgInv uses.
		if (nBuckets > (SMSG_RETENTION / SMSG_BUCKET_LEN) + 1)
		{
			LogPrint("smsg", "Peer asked for more buckets than possible %u, %u.\n", nBuckets, (SMSG_RETENTION / SMSG_BUCKET_LEN) + 1);
			
			Misbehaving(pfrom->GetId(), 1);
			
			return false;
		}
		
		if (fDebugSmsg)
		{
			LogPrint("smsg", "smsgShow: peer wants to see content of %u buckets.\n", nBuckets);
		}
		
		std::map<int64_t, DigitalNote::SMSG::Bucket>::iterator itb;
		std::set<DigitalNote::SMSG::Token>::iterator it;
		std::vector<uint8_t> vchDataOut;
		std::set<int64_t> setShown; // v2.0.0.9 rc12: answer each bucket time once
		int64_t time;
		uint8_t* pIn = &vchData[4];
		
		for (uint32_t i = 0; i < nBuckets; ++i, pIn += 8)
		{
			// v2.0.0.9 rc12: stop once the peer's send buffer is full
			if (pfrom->nSendSize >= SendBufferSize())
			{
				break;
			}
			
			memcpy(&time, pIn, 8);
			
			if (!setShown.insert(time).second)
			{
				continue;
			}
			
			{
				LOCK(DigitalNote::SMSG::ext_cs);
				
				itb = DigitalNote::SMSG::ext_buckets.find(time);
				if (itb == DigitalNote::SMSG::ext_buckets.end())
				{
					if (fDebugSmsg)
					{
						LogPrint("smsg", "Don't have bucket %d.\n", time);
					}
					
					continue;
				}

				std::set<DigitalNote::SMSG::Token>& tokenSet = (*itb).second.setTokens;

				try { vchDataOut.resize(8 + 16 * tokenSet.size()); } catch (std::exception& e)
				{
					LogPrint("smsg", "vchDataOut.resize %u threw: %s.\n", 8 + 16 * tokenSet.size(), e.what());
					
					continue;
				}
				
				memcpy(&vchDataOut[0], &time, 8);

				uint8_t* p = &vchDataOut[8];
				
				for (it = tokenSet.begin(); it != tokenSet.end(); ++it)
				{
					memcpy(p, &it->timestamp, 8);
					memcpy(p+8, &it->sample, 8);

					p += 16;
				}
			}
			
			pfrom->PushMessage("smsgHave", vchDataOut);
		}
	}
	else if (strCommand == "smsgHave")
	{
		// -- peer has these messages in bucket
		std::vector<uint8_t> vchData;
		
		vRecv >> vchData;

		if (vchData.size() < 8)
		{
			return false;
		}
		
		int n = (vchData.size() - 8) / 16;

		int64_t time;
		memcpy(&time, &vchData[0], 8);

		// -- Check time valid:
		int64_t now = GetTime();
		
		if (time < now - SMSG_RETENTION)
		{
			if (fDebugSmsg)
			{
				LogPrint("smsg", "Not interested in peer bucket %d, has expired.\n", time);
			}
			
			return false;
		}
		
		if (time > now + SMSG_TIME_LEEWAY)
		{
			if (fDebugSmsg)
			{
				LogPrint("smsg", "Not interested in peer bucket %d, in the future.\n", time);
			}
			
			Misbehaving(pfrom->GetId(), 1);
			
			return false;
		}
		
		std::vector<uint8_t> vchDataOut;
		
		{
			LOCK(DigitalNote::SMSG::ext_cs);
			
			if (DigitalNote::SMSG::ext_buckets[time].nLockCount > 0)
			{
				if (fDebugSmsg)
				{
					LogPrint("smsg", "Bucket %d lock count %u, waiting for message data from peer %u.\n",
						time,
						DigitalNote::SMSG::ext_buckets[time].nLockCount,
						DigitalNote::SMSG::ext_buckets[time].nLockPeerId
					);
				}
				
				return false;
			}

			if (fDebugSmsg)
			{
				LogPrint("smsg", "Sifting through bucket %d.\n", time);
			}
			
			vchDataOut.resize(8);
			memcpy(&vchDataOut[0], &vchData[0], 8);

			std::set<DigitalNote::SMSG::Token>& tokenSet = DigitalNote::SMSG::ext_buckets[time].setTokens;
			std::set<DigitalNote::SMSG::Token>::iterator it;
			DigitalNote::SMSG::Token token;
			uint8_t* p = &vchData[8];

			for (int i = 0; i < n; ++i)
			{
				memcpy(&token.timestamp, p, 8);
				memcpy(&token.sample, p+8, 8);

				it = tokenSet.find(token);
				if (it == tokenSet.end())
				{
					int nd = vchDataOut.size();
					
					try
					{
						vchDataOut.resize(nd + 16);
					}
					catch (std::exception& e)
					{
						LogPrint("smsg", "vchDataOut.resize %d threw: %s.\n", nd + 16, e.what());
						
						continue;
					}

					memcpy(&vchDataOut[nd], p, 16);
				}

				p += 16;
			}
		}
		
		if (vchDataOut.size() > 8)
		{
			if (fDebugSmsg)
			{
				LogPrint("smsg", "Asking peer for %u messages.\n", (vchDataOut.size() - 8) / 16);
				LogPrint("smsg", "Locking bucket %u for peer %d.\n", time, pfrom->id);
			}
			
			{
				LOCK(DigitalNote::SMSG::ext_cs);
				
				DigitalNote::SMSG::ext_buckets[time].nLockCount   = 3; // lock this bucket for at most 3 * SMSG_THREAD_DELAY seconds, unset when peer sends smsgMsg
				DigitalNote::SMSG::ext_buckets[time].nLockPeerId  = pfrom->id;
			}
			
			pfrom->PushMessage("smsgWant", vchDataOut);
		}
	}
	else if (strCommand == "smsgWant")
	{
		std::vector<uint8_t> vchData;
		
		vRecv >> vchData;

		if (vchData.size() < 8)
		{
			return false;
		}
		
		std::vector<uint8_t> vchOne;
		std::vector<uint8_t> vchBunch;

		vchBunch.resize(4+8); // nmessages + bucketTime

		int n = (vchData.size() - 8) / 16;

		int64_t time;
		uint32_t nBunch = 0;
		std::map<int64_t, DigitalNote::SMSG::Bucket>::iterator itb;
		
		memcpy(&time, &vchData[0], 8);
		
		{
			LOCK(DigitalNote::SMSG::ext_cs);
			
			itb = DigitalNote::SMSG::ext_buckets.find(time);
			if (itb == DigitalNote::SMSG::ext_buckets.end())
			{
				if (fDebugSmsg)
				{
					LogPrint("smsg", "Don't have bucket %d.\n", time);
				}
				
				return false;
			}

			std::set<DigitalNote::SMSG::Token>& tokenSet = itb->second.setTokens;
			std::set<DigitalNote::SMSG::Token>::iterator it;
			DigitalNote::SMSG::Token token;
			uint8_t* p = &vchData[8];
			
			for (int i = 0; i < n; ++i)
			{
				memcpy(&token.timestamp, p, 8);
				memcpy(&token.sample, p+8, 8);

				it = tokenSet.find(token);
				
				if (it == tokenSet.end())
				{
					if (fDebugSmsg)
					{
						LogPrint("smsg", "Don't have wanted message %d.\n", token.timestamp);
					}
				}
				else
				{
					//LogPrint("smsg", "Have message at %d.\n", it->offset); // DEBUG
					token.offset = it->offset;
					//LogPrint("smsg", "winb before DigitalNote::SMSG::Retrieve %d.\n", token.timestamp);

					// -- place in vchOne so if DigitalNote::SMSG::Retrieve fails it won't corrupt vchBunch
					if (DigitalNote::SMSG::Retrieve(token, vchOne) == 0)
					{
						nBunch++;
						
						vchBunch.insert(vchBunch.end(), vchOne.begin(), vchOne.end()); // append
					}
					else
					{
						LogPrint("smsg", "DigitalNote::SMSG::Retrieve failed %d.\n", token.timestamp);
					}

					if (nBunch >= 500 || vchBunch.size() >= 96000)
					{
						if (fDebugSmsg)
						{
							LogPrint("smsg", "Break bunch %u, %u.\n", nBunch, vchBunch.size());
						}
						
						break; // end here, peer will send more want messages if needed.
					}
				}
				
				p += 16;
			}
		}
		
		if (nBunch > 0)
		{
			if (fDebugSmsg)
			{
				LogPrint("smsg", "Sending block of %u messages for bucket %d.\n", nBunch, time);
			}
			
			memcpy(&vchBunch[0], &nBunch, 4);
			memcpy(&vchBunch[4], &time, 8);
			
			pfrom->PushMessage("smsgMsg", vchBunch);
		}
	}
	else if (strCommand == "smsgMsg")
	{
		std::vector<uint8_t> vchData;
		
		vRecv >> vchData;

		if (fDebugSmsg)
		{
			LogPrint("smsg", "smsgMsg vchData.size() %u.\n", vchData.size());
		}
		
		DigitalNote::SMSG::Receive(pfrom, vchData);
	}
	else if (strCommand == "smsgMatch")
	{
		std::vector<uint8_t> vchData;
		
		vRecv >> vchData;

		if (vchData.size() < 8)
		{
			LogPrint("smsg", "smsgMatch, not enough data %u.\n", vchData.size());
			
			Misbehaving(pfrom->GetId(), 1);
			
			return false;
		}

		int64_t time;
		int64_t now = GetTime();
		
		memcpy(&time, &vchData[0], 8);
		
		if (time > now + SMSG_TIME_LEEWAY)
		{
			LogPrint("smsg", "Warning: Peer buckets matched in the future: %d.\nEither this node or the peer node has the incorrect time set.\n", time);
			
			if (fDebugSmsg)
			{
				LogPrint("smsg", "Peer match time set to now.\n");
			}
			
			time = now;
		}
		
		{
			LOCK(pfrom->smsgData.cs_smsg_net);
			
			pfrom->smsgData.lastMatched = time;
		}
		
		if (fDebugSmsg)
		{
			LogPrint("smsg", "Peer buckets matched at %d.\n", time);
		}
	}
	else if (strCommand == "smsgPing")
	{
		// -- smsgPing is the initial message, send reply
		pfrom->PushMessage("smsgPong");
	}
	else if (strCommand == "smsgPong")
	{
		if (fDebugSmsg)
		{
			 LogPrint("smsg", "Peer replied, secure messaging enabled.\n");
		}
		
		{
			LOCK(pfrom->smsgData.cs_smsg_net);
			
			pfrom->smsgData.fEnabled = true;
		}	
	}
	else if (strCommand == "smsgDisabled")
	{
		// -- peer has disabled secure messaging.
		{
			LOCK(pfrom->smsgData.cs_smsg_net);
			
			pfrom->smsgData.fEnabled = false;
		}
		
		if (fDebugSmsg)
		{
			LogPrint("smsg", "Peer %d has disabled secure messaging.\n", pfrom->id);
		}
	}
	else if (strCommand == "smsgIgnore")
	{
		// peer is reporting that it will ignore this node until time.
		// Ignore peer too
		std::vector<uint8_t> vchData;
		vRecv >> vchData;

		if (vchData.size() < 8)
		{
			LogPrint("smsg", "smsgIgnore, not enough data %u.\n", vchData.size());
			
			Misbehaving(pfrom->GetId(), 1);
			
			return false;
		}

		int64_t time;
		memcpy(&time, &vchData[0], 8);
		
		{
			LOCK(pfrom->smsgData.cs_smsg_net);
			
			pfrom->smsgData.ignoreUntil = time;
		}
		
		if (fDebugSmsg)
		{
			LogPrint("smsg", "Peer %d is ignoring this node until %d, ignore peer too.\n", pfrom->id, time);
		}
	}

	return true;
}

bool SendData(CNode* pto, bool fSendTrickle)
{
	/*
		Called from ProcessMessage
		Runs in ThreadMessageHandler2
	*/

	LOCK(pto->smsgData.cs_smsg_net);

	//LogPrint("smsg", "DigitalNote::SMSG::SendData() %s.\n", pto->addrName.c_str());

	int64_t now = GetTime();

	if (pto->smsgData.lastSeen == 0)
	{
		// -- first contact
		if (fDebugSmsg)
		{
			LogPrint("smsg", "DigitalNote::SMSG::SendData() new node %s, peer id %u.\n", pto->addrName.c_str(), pto->id);
		}
		
		// -- Send smsgPing once, do nothing until receive 1st smsgPong (then set fEnabled)
		pto->PushMessage("smsgPing");
		pto->smsgData.lastSeen = GetTime();
		
		return true;
	}
	else if (!pto->smsgData.fEnabled ||
			now - pto->smsgData.lastSeen < SMSG_SEND_DELAY ||
			now < pto->smsgData.ignoreUntil)
	{
		return true;
	}

	// -- When nWakeCounter == 0, resend bucket inventory.
	if (pto->smsgData.nWakeCounter < 1)
	{
		pto->smsgData.lastMatched = 0;
		pto->smsgData.nWakeCounter = 10 + GetRandInt(300);  // set to a random time between [10, 300] * SMSG_SEND_DELAY seconds

		if (fDebugSmsg)
		{
			LogPrint("smsg", "DigitalNote::SMSG::SendData(): nWakeCounter expired, sending bucket inventory to %s.\n"
				"Now %d next wake counter %u\n",
				pto->addrName.c_str(),
				now, pto->smsgData.nWakeCounter
			);
		}
	}
	
	pto->smsgData.nWakeCounter--;

	{
		LOCK(DigitalNote::SMSG::ext_cs);
		
		std::map<int64_t, DigitalNote::SMSG::Bucket>::iterator it;

		uint32_t nBuckets = DigitalNote::SMSG::ext_buckets.size();
		if (nBuckets > 0) // no need to send keep alive pkts, coin messages already do that
		{
			std::vector<uint8_t> vchData;
			// should reserve?
			vchData.reserve(4 + nBuckets*16); // timestamp + size + hash

			uint32_t nBucketsShown = 0;
			vchData.resize(4);

			uint8_t* p = &vchData[4];
			for (it = DigitalNote::SMSG::ext_buckets.begin(); it != DigitalNote::SMSG::ext_buckets.end(); ++it)
			{
				DigitalNote::SMSG::Bucket &bkt = it->second;

				uint32_t nMessages = bkt.setTokens.size();

				if (bkt.timeChanged < pto->smsgData.lastMatched		// peer has this bucket
					|| nMessages < 1)								// this bucket is empty
				{
					continue;
				}
				
				uint32_t hash = bkt.hash;

				try
				{
					vchData.resize(vchData.size() + 16);
				}
				catch (std::exception& e)
				{
					LogPrint("smsg", "vchData.resize %u threw: %s.\n", vchData.size() + 16, e.what());
					
					continue;
				}
				
				memcpy(p, &it->first, 8);
				memcpy(p+8, &nMessages, 4);
				memcpy(p+12, &hash, 4);

				p += 16;
				nBucketsShown++;
				
				//if (fDebug)
				//	LogPrint("smsg", "Sending bucket %d, size %d \n", it->first, it->second.size());
			}

			if (vchData.size() > 4)
			{
				memcpy(&vchData[0], &nBucketsShown, 4);
				
				if (fDebugSmsg)
				{
					LogPrint("smsg", "Sending %d bucket headers.\n", nBucketsShown);
				}
				
				pto->PushMessage("smsgInv", vchData);
			}
		}
	}

	pto->smsgData.lastSeen = GetTime();

	return true;
}

int InsertAddress(CKeyID& hashKey, CPubKey& pubKey)
{
	int rv;
	
	{
		LOCK(DigitalNote::SMSG::ext_cs_db);
		
		DigitalNote::SMSG::DB addrpkdb;

		if (!addrpkdb.Open("cr+"))
		{
			return 1;
		}
		
		rv = DigitalNote::SMSG::_InsertAddress(hashKey, pubKey, addrpkdb);
	}
	
	return rv;
}

bool ScanBlock(CBlock& block)
{
	// - scan block for public key addresses
	if (!DigitalNote::SMSG::ext_options.fScanIncoming)
	{
		return true;
	}
	
	if (fDebugSmsg)
	{
		LogPrint("smsg", "DigitalNote::SMSG::ScanBlock().\n");
	}
	
	uint32_t nTransactions = 0;
	uint32_t nElements = 0;
	uint32_t nPubkeys = 0;
	uint32_t nDuplicates = 0;

	{
		LOCK(DigitalNote::SMSG::ext_cs_db);
		
		CTxDB txdb("r");
		DigitalNote::SMSG::DB addrpkdb;
		
		if (!addrpkdb.Open("cw") || !addrpkdb.TxnBegin())
		{
			return false;
		}
		
		_ScanBlock(block, txdb, addrpkdb, nTransactions, nElements, nPubkeys, nDuplicates);

		addrpkdb.TxnCommit();
	}

	if (fDebugSmsg)
	{
		LogPrint("smsg", "Found %u transactions, %u elements, %u new public keys, %u duplicates.\n", nTransactions, nElements, nPubkeys, nDuplicates);
	}
	
	return true;
}

bool ScanChainForPublicKeys(CBlockIndex* pindexStart)
{
	LogPrint("smsg", "Scanning block chain for public keys.\n");

	int64_t nStart = GetTimeMillis();

	if (fDebugSmsg)
	{
		LogPrint("smsg", "From height %u.\n", pindexStart->nHeight);
	}
	
	// public keys are in txin.scriptSig
	// matching addresses are in scriptPubKey of txin's referenced output

	uint32_t nBlocks = 0;
	uint32_t nTransactions = 0;
	uint32_t nInputs = 0;
	uint32_t nPubkeys = 0;
	uint32_t nDuplicates = 0;

	{
		LOCK(DigitalNote::SMSG::ext_cs_db);

		CTxDB txdb("r");
		DigitalNote::SMSG::DB addrpkdb;
		
		if (!addrpkdb.Open("cw") || !addrpkdb.TxnBegin())
		{
			return false;
		}
		
		CBlockIndex* pindex = pindexStart;
		
		while (pindex)
		{
			nBlocks++;
			
			CBlock block;
			block.ReadFromDisk(pindex, true);

			_ScanBlock(block, txdb, addrpkdb, nTransactions, nInputs, nPubkeys, nDuplicates);

			pindex = pindex->pnext;
		}

		addrpkdb.TxnCommit();
	}

	LogPrint("smsg", "Scanned %u blocks, %u transactions, %u inputs\n", nBlocks, nTransactions, nInputs);
	LogPrint("smsg", "Found %u public keys, %u duplicates.\n", nPubkeys, nDuplicates);
	LogPrint("smsg", "Took %d ms\n", GetTimeMillis() - nStart);

	return true;
}

bool ScanBlockChain()
{
	TRY_LOCK(cs_main, lockMain);

	if (lockMain)
	{
		CBlockIndex *pindexScan = pindexGenesisBlock;
		
		if (pindexScan == NULL)
		{
			LogPrint("smsg", "Error: pindexGenesisBlock not set.\n");
			
			return false;
		}
		
		try
		{ // -- in try to catch errors opening db,
			if (!DigitalNote::SMSG::ScanChainForPublicKeys(pindexScan))
			{
				return false;
			}
		}
		catch (std::exception& e)
		{
			LogPrint("smsg", "DigitalNote::SMSG::ScanChainForPublicKeys() threw: %s.\n", e.what());
			
			return false;
		}
	}
	else
	{
		LogPrint("smsg", "DigitalNote::SMSG::ScanChainForPublicKeys() Could not lock main.\n");
		
		return false;
	}

	return true;
}

bool ScanBuckets()
{
	if (fDebugSmsg)
	{
		LogPrint("smsg", "DigitalNote::SMSG::ScanBuckets()\n");
	}

	if (!DigitalNote::SMSG::ext_enabled || pwalletMain->IsLocked())
	{
		return false;
	}

	int64_t  mStart = GetTimeMillis();
	int64_t  now = GetTime();
	uint32_t nFiles = 0;
	uint32_t nMessages = 0;
	uint32_t nFoundMessages = 0;

	boost::filesystem::path pathSmsgDir = GetDataDir() / "smsgStore";
	boost::filesystem::directory_iterator itend;

	if (!boost::filesystem::exists(pathSmsgDir) || !boost::filesystem::is_directory(pathSmsgDir))
	{
		LogPrint("smsg", "Message store directory does not exist.\n");
		
		return 0; // not an error
	}

	DigitalNote::SMSG::SecureMessage smsg;
	std::vector<uint8_t> vchData;

	for (boost::filesystem::directory_iterator itd(pathSmsgDir) ; itd != itend ; ++itd)
	{
		if (!boost::filesystem::is_regular_file(itd->status()))
		{
			continue;
		}
		
		std::string fileType = (*itd).path().extension().string();

		if (fileType.compare(".dat") != 0)
		{
			continue;
		}
		
		std::string fileName = (*itd).path().filename().string();
		
		if (fDebugSmsg)
		{
			LogPrint("smsg", "Processing file: %s.\n", fileName.c_str());
		}
		
		nFiles++;

		// TODO files must be split if > 2GB
		// time_noFile.dat
		size_t sep = fileName.find_first_of("_");
		if (sep == std::string::npos)
		{
			continue;
		}
		
		std::string stime = fileName.substr(0, sep);
		int64_t fileTime = boost::lexical_cast<int64_t>(stime);

		if (fileTime < now - SMSG_RETENTION)
		{
			LogPrint("smsg", "Dropping file %s, expired.\n", fileName.c_str());
			
			try
			{
				boost::filesystem::remove((*itd).path());
			}
			catch (const boost::filesystem::filesystem_error& ex)
			{
				LogPrint("smsg", "Error removing bucket file %s, %s.\n", fileName.c_str(), ex.what());
			}
			
			continue;
		}

		if (boost::algorithm::ends_with(fileName, "_wl.dat"))
		{
			if (fDebugSmsg)
			{
				LogPrint("smsg", "Skipping wallet locked file: %s.\n", fileName.c_str());
			}
			
			continue;
		}

		{
			LOCK(DigitalNote::SMSG::ext_cs);
			
			FILE *fp;
			errno = 0;
			
			if (!(fp = fopen((*itd).path().string().c_str(), "rb")))
			{
				LogPrint("smsg", "Error opening file: %s\n", strerror(errno));
				
				continue;
			}

			for (;;)
			{
				errno = 0;
				
				if (fread(&smsg.hash[0], sizeof(uint8_t), SMSG_HDR_LEN, fp) != (size_t)SMSG_HDR_LEN)
				{
					if (errno != 0)
					{
						LogPrint("smsg", "fread header failed: %s\n", strerror(errno));
					}
					
					break;
				}

				try
				{
					vchData.resize(smsg.nPayload);
				}
				catch (std::exception& e)
				{
					LogPrint("smsg", "DigitalNote::SMSG::WalletUnlocked(): Could not resize vchData, %u, %s\n", smsg.nPayload, e.what());
					
					fclose(fp);
					
					return 1;
				}

				if (fread(&vchData[0], sizeof(uint8_t), smsg.nPayload, fp) != smsg.nPayload)
				{
					LogPrint("smsg", "fread data failed: %s\n", strerror(errno));
					
					break;
				}

				// -- don't report to gui,
				int rv = DigitalNote::SMSG::ScanMessage(&smsg.hash[0], &vchData[0], smsg.nPayload, false);

				if (rv == 0)
				{
					nFoundMessages++;
				}

				nMessages ++;
			}

			fclose(fp);

			try {
				boost::filesystem::remove((*itd).path());
			}
			catch (const boost::filesystem::filesystem_error& ex)
			{
				LogPrint("smsg", "Error removing wl file %s - %s\n", fileName.c_str(), ex.what());
				
				return 1;
			}
		}
	}

	LogPrint("smsg", "Processed %u files, scanned %u messages, received %u messages.\n", nFiles, nMessages, nFoundMessages);
	LogPrint("smsg", "Took %d ms\n", GetTimeMillis() - mStart);

	return true;
}

int WalletUnlocked()
{
	/*
	When the wallet is unlocked, scan messages received while wallet was locked.
	*/
	if (!DigitalNote::SMSG::ext_enabled)
	{
		return 0;
	}

	LogPrint("smsg", "DigitalNote::SMSG::WalletUnlocked()\n");

	if (pwalletMain->IsLocked())
	{
		LogPrint("smsg", "Error: Wallet is locked.\n");
		
		return 1;
	}

	int64_t  now = GetTime();
	uint32_t nFiles = 0;
	uint32_t nMessages = 0;
	uint32_t nFoundMessages = 0;

	boost::filesystem::path pathSmsgDir = GetDataDir() / "smsgStore";
	boost::filesystem::directory_iterator itend;

	if (!boost::filesystem::exists(pathSmsgDir)
		|| !boost::filesystem::is_directory(pathSmsgDir))
	{
		LogPrint("smsg", "Message store directory does not exist.\n");
		
		return 0; // not an error
	}

	DigitalNote::SMSG::SecureMessage smsg;
	std::vector<uint8_t> vchData;

	for (boost::filesystem::directory_iterator itd(pathSmsgDir) ; itd != itend ; ++itd)
	{
		if (!boost::filesystem::is_regular_file(itd->status()))
		{
			continue;
		}
		
		std::string fileName = (*itd).path().filename().string();
		if (!boost::algorithm::ends_with(fileName, "_wl.dat"))
		{
			continue;
		}
		
		if (fDebugSmsg)
		{
			LogPrint("smsg", "Processing file: %s.\n", fileName.c_str());
		}
		
		nFiles++;

		// TODO files must be split if > 2GB
		// time_noFile_wl.dat
		size_t sep = fileName.find_first_of("_");
		
		if (sep == std::string::npos)
		{
			continue;
		}
		
		std::string stime = fileName.substr(0, sep);
		int64_t fileTime = boost::lexical_cast<int64_t>(stime);

		if (fileTime < now - SMSG_RETENTION)
		{
			LogPrint("smsg", "Dropping wallet locked file %s, expired.\n", fileName.c_str());
			
			try
			{
				boost::filesystem::remove((*itd).path());
			}
			catch (const boost::filesystem::filesystem_error& ex)
			{
				LogPrint("smsg", "Error removing wl file %s - %s\n", fileName.c_str(), ex.what());
				
				return 1;
			}
			
			continue;
		}

		{
			LOCK(DigitalNote::SMSG::ext_cs);
			
			FILE *fp;
			errno = 0;
			
			if (!(fp = fopen((*itd).path().string().c_str(), "rb")))
			{
				LogPrint("smsg", "Error opening file: %s\n", strerror(errno));
				
				continue;
			}

			for (;;)
			{
				errno = 0;
				
				if (fread(&smsg.hash[0], sizeof(uint8_t), SMSG_HDR_LEN, fp) != (size_t)SMSG_HDR_LEN)
				{
					if (errno != 0)
					{
						LogPrint("smsg", "fread header failed: %s\n", strerror(errno));
					}
					
					break;
				}

				try { vchData.resize(smsg.nPayload); } catch (std::exception& e)
				{
					LogPrint("smsg", "DigitalNote::SMSG::WalletUnlocked(): Could not resize vchData, %u, %s\n", smsg.nPayload, e.what());
					
					fclose(fp);
					
					return 1;
				}

				if (fread(&vchData[0], sizeof(uint8_t), smsg.nPayload, fp) != smsg.nPayload)
				{
					LogPrint("smsg", "fread data failed: %s\n", strerror(errno));
					
					break;
				}

				// -- don't report to gui,
				int rv = DigitalNote::SMSG::ScanMessage(&smsg.hash[0], &vchData[0], smsg.nPayload, false);

				if (rv == 0)
				{
					nFoundMessages++;
				}

				nMessages ++;
			}

			fclose(fp);

			try
			{
				boost::filesystem::remove((*itd).path());
			}
			catch (const boost::filesystem::filesystem_error& ex)
			{
				LogPrint("smsg", "Error removing wl file %s - %s\n", fileName.c_str(), ex.what());
				
				return 1;
			}
		}
	}

	LogPrint("smsg", "Processed %u files, scanned %u messages, received %u messages.\n", nFiles, nMessages, nFoundMessages);

	// -- notify gui
	DigitalNote::SMSG::ext_signal_NotifyWalletUnlocked();
	
	return 0;
}

int WalletKeyChanged(std::string sAddress, std::string sLabel, ChangeType mode)
{
	if (!DigitalNote::SMSG::ext_enabled)
	{
		return 0;
	}
	
	LogPrint("smsg", "DigitalNote::SMSG::WalletKeyChanged()\n");

	{
		LOCK(DigitalNote::SMSG::ext_cs);

		switch(mode)
		{
			case CT_NEW:
			{
				// v2.0.0.9 rc13: called by CWallet::SetAddressBookName for each new
				// address of this wallet.  An address already listed is left as it
				// is; a new one gets the newAddressRecv / newAddressAnon options.
				bool fListed = false;

				for (std::vector<DigitalNote::SMSG::Address>::iterator it = DigitalNote::SMSG::ext_addresses.begin(); it != DigitalNote::SMSG::ext_addresses.end(); ++it)
				{
					if (it->sAddress == sAddress)
					{
						fListed = true;

						break;
					}
				}

				if (fListed)
				{
					break;
				}

				DigitalNote::SMSG::ext_addresses.push_back(
					DigitalNote::SMSG::Address(
						sAddress,
						DigitalNote::SMSG::ext_options.fNewAddressRecv,
						DigitalNote::SMSG::ext_options.fNewAddressAnon
					)
				);
				
				break;
			}
			
			case CT_DELETED:
			{
				std::vector<DigitalNote::SMSG::Address>::iterator it;
				
				for (it = DigitalNote::SMSG::ext_addresses.begin(); it != DigitalNote::SMSG::ext_addresses.end(); ++it)
				{
					if (sAddress != it->sAddress)
					{
						continue;
					}
					
					DigitalNote::SMSG::ext_addresses.erase(it);
					
					break;
				}
				
				break;
			}
			
			default:
			{
				break;
			}
		}
	}

	return 0;
}

int ScanMessage(uint8_t *pHeader, uint8_t *pPayload, uint32_t nPayload, bool reportToGui)
{
	/*
	Check if message belongs to this node.
	If so add to inbox db.

	if !reportToGui don't fire DigitalNote::SMSG::ext_signal_NotifyInboxChanged
	 - loads messages received when wallet locked in bulk.

	returns
		0 success,
		1 error
		2 no match
		3 wallet is locked - message stored for scanning later.
	*/

	if (fDebugSmsg)
	{
		LogPrint("smsg", "DigitalNote::SMSG::ScanMessage()\n");
	}
	
	if (pwalletMain->IsLocked())
	{
		if (fDebugSmsg)
		{
			LogPrint("smsg", "ScanMessage: Wallet is locked, storing message to scan later.\n");
		}
		
		int rv;
		if ((rv = DigitalNote::SMSG::StoreUnscanned(pHeader, pPayload, nPayload)) != 0)
		{
			return 1;
		}
		
		return 3;
	}

	std::string addressTo;
	DigitalNote::SMSG::Message msg;
	bool fOwnMessage = false;

	for (std::vector<DigitalNote::SMSG::Address>::iterator it = DigitalNote::SMSG::ext_addresses.begin(); it != DigitalNote::SMSG::ext_addresses.end(); ++it)
	{
		if (!it->fReceiveEnabled)
		{
			continue;
		}
		
		CDigitalNoteAddress coinAddress(it->sAddress);
		addressTo = coinAddress.ToString();

		if (!it->fReceiveAnon)
		{
			// -- have to do full decrypt to see address from
			if (DigitalNote::SMSG::Decrypt(false, addressTo, pHeader, pPayload, nPayload, msg) == 0)
			{
				if (fDebugSmsg)
				{
					LogPrint("smsg", "Decrypted message with %s.\n", addressTo.c_str());
				}
				
				if (msg.sFromAddress.compare("anon") != 0)
				{
					fOwnMessage = true;
				}
				
				break;
			}
		}
		else
		{
			if (DigitalNote::SMSG::Decrypt(false, addressTo, pHeader, pPayload, nPayload, msg) == 0)
			{
				if (fDebugSmsg)
				{
					LogPrint("smsg", "Decrypted message with %s.\n", addressTo.c_str());
				}
				
				fOwnMessage = true;
				
				break;
			}
		}
	}

	if (fOwnMessage)
	{
		// -- save to inbox
		DigitalNote::SMSG::SecureMessage* psmsg = (DigitalNote::SMSG::SecureMessage*) pHeader;
		std::string sPrefix("im");
		
		uint8_t chKey[18];
		memcpy(&chKey[0], sPrefix.data(), 2);
		memcpy(&chKey[2], &psmsg->timestamp, 8);
		memcpy(&chKey[10], pPayload, 8);

		DigitalNote::SMSG::Stored smsgInbox;
		
		smsgInbox.timeReceived = GetTime();
		smsgInbox.status = (SMSG_MASK_UNREAD) & 0xFF;
		smsgInbox.sAddrTo = addressTo;

		// -- data may not be contiguous
		try
		{
			smsgInbox.vchMessage.resize(SMSG_HDR_LEN + nPayload);
		}
		catch (std::exception& e)
		{
			LogPrint("smsg", "DigitalNote::SMSG::ScanMessage(): Could not resize vchData, %u, %s\n", SMSG_HDR_LEN + nPayload, e.what());
			
			return 1;
		}
		
		memcpy(&smsgInbox.vchMessage[0], pHeader, SMSG_HDR_LEN);
		memcpy(&smsgInbox.vchMessage[SMSG_HDR_LEN], pPayload, nPayload);

		{
			LOCK(DigitalNote::SMSG::ext_cs_db);
			
			DigitalNote::SMSG::DB dbInbox;

			if (dbInbox.Open("cw"))
			{
				if (dbInbox.ExistsSmesg(chKey))
				{
					if (fDebugSmsg)
					{
						LogPrint("smsg", "Message already exists in inbox db.\n");
					}
				}
				else
				{
					dbInbox.WriteSmesg(chKey, smsgInbox);

					if (reportToGui)
					{
						DigitalNote::SMSG::ext_signal_NotifyInboxChanged(smsgInbox);

						LogPrint("webwallet", "webwallet: Sending update message in update to webwallet \n");
						
						char cbuf[256];
						json_spirit::Object messageObject;
						
						messageObject.push_back(json_spirit::Pair("received", getTimeString(smsgInbox.timeReceived, cbuf, sizeof(cbuf))));
						messageObject.push_back(json_spirit::Pair("sent", getTimeString(msg.timestamp, cbuf, sizeof(cbuf))));
						messageObject.push_back(json_spirit::Pair("from", msg.sFromAddress));
						messageObject.push_back(json_spirit::Pair("to", smsgInbox.sAddrTo));
						messageObject.push_back(json_spirit::Pair("text", (char*)&msg.vchMessage[0]));

						json_spirit::Object payload;
						
						payload.push_back(json_spirit::Pair("type", "messagesIn"));
						payload.push_back(json_spirit::Pair("data", messageObject));
						
						DigitalNote::SMSG::ext_signal_NotifyInboxChangedJson(payload);
						
						LogPrint("webwallet", "webwallet: Finished sending update message in update to webwallet \n");
					}
					
					LogPrint("smsg", "SecureMsg saved to inbox, received with %s.\n", addressTo.c_str());
				}
			}
		}
	}

	return 0;
}

int GetLocalKey(CKeyID& ckid, CPubKey& cpkOut)
{
	if (fDebugSmsg)
	{
		LogPrint("smsg", "DigitalNote::SMSG::GetLocalKey()\n");
	}
	
	if (!pwalletMain->GetPubKey(ckid, cpkOut))
	{
		return 4;
	}
	
	if (!cpkOut.IsValid() || !cpkOut.IsCompressed())
	{
		LogPrint("smsg", "Public key is invalid %s.\n", HexStr(cpkOut).c_str());
		
		return 1;
	}

	return 0;
}

int GetLocalPublicKey(std::string& strAddress, std::string& strPublicKey)
{
	/* returns
		0 success,
		1 error
		2 invalid address
		3 address does not refer to a key
		4 address not in wallet
	*/

	//if (fDebugSmsg)
	//{
	//   LogPrint("smsg", "DigitalNote::SMSG::GetLocalPublicKey().\n");
	//}

	CDigitalNoteAddress address;
	if (!address.SetString(strAddress))
	{
		return 2; // Invalid coin address
	}

	CKeyID keyID;
	if (!address.GetKeyID(keyID))
	{
		return 3;
	}

	int rv;
	CPubKey pubKey;

	if ((rv = DigitalNote::SMSG::GetLocalKey(keyID, pubKey)) != 0)
	{
		return rv;
	}

	strPublicKey = EncodeBase58(pubKey.begin(), pubKey.end());

	return 0;
}

int GetStoredKey(CKeyID& ckid, CPubKey& cpkOut)
{
	/* returns
		0 success,
		1 error
		2 public key not in database
	*/
	if (fDebugSmsg)
	{
		LogPrint("smsg", "DigitalNote::SMSG::GetStoredKey().\n");
	}
	
	{
		LOCK(DigitalNote::SMSG::ext_cs_db);
		
		DigitalNote::SMSG::DB addrpkdb;

		if (!addrpkdb.Open("r"))
		{
			return 1;
		}
		
		if (!addrpkdb.ReadPK(ckid, cpkOut))
		{
			//LogPrint("smsg", "addrpkdb.Read failed: %s.\n", coinAddress.ToString().c_str());
			
			return 2;
		}
	}

	return 0;
}

int AddAddress(std::string& address, std::string& publicKey)
{
	/*
		Add address and matching public key to the database
		address and publicKey are in base58

		returns
			0 success
			1 error
			2 publicKey is invalid
			3 publicKey != address
			4 address is already in db
			5 address is invalid
	*/
	CDigitalNoteAddress coinAddress(address);

	if (!coinAddress.IsValid())
	{
		LogPrint("smsg", "%s - Address is not valid: %s.\n", __func__, address.c_str());
		
		return 5;
	}

	CKeyID hashKey;

	if (!coinAddress.GetKeyID(hashKey))
	{
		LogPrint("smsg", "%s - coinAddress.GetKeyID failed: %s.\n", __func__, coinAddress.ToString().c_str());
		
		return 5;
	}

	std::vector<uint8_t> vchTest;
	DecodeBase58(publicKey, vchTest);
	CPubKey pubKey(vchTest);

	// -- check that public key matches address hash
	CPubKey pubKeyT(pubKey);
	if (!pubKeyT.IsValid())
	{
		LogPrint("smsg", "%s - Invalid PubKey.\n", __func__);
		
		return 2;
	}

	CKeyID keyIDT = pubKeyT.GetID();
	CDigitalNoteAddress addressT(keyIDT);

	if (addressT.ToString().compare(address) != 0)
	{
		LogPrint("smsg", "%s - Public key does not hash to address, addressT %s.\n", __func__, addressT.ToString().c_str());
		
		return 3;
	}

	return DigitalNote::SMSG::InsertAddress(hashKey, pubKey);
}

int Retrieve(DigitalNote::SMSG::Token &token, std::vector<uint8_t>& vchData)
{
	if (fDebugSmsg)
	{
		LogPrint("smsg", "DigitalNote::SMSG::Retrieve() %d.\n", token.timestamp);
	}

	// -- has DigitalNote::SMSG::ext_cs lock from DigitalNote::SMSG::ReceiveData

	boost::filesystem::path pathSmsgDir = GetDataDir() / "smsgStore";

	//LogPrint("smsg", "token.offset %d.\n", token.offset); // DEBUG
	int64_t bucket = token.timestamp - (token.timestamp % SMSG_BUCKET_LEN);
	std::string fileName = boost::lexical_cast<std::string>(bucket) + "_01.dat";
	boost::filesystem::path fullpath = pathSmsgDir / fileName;

	//LogPrint("smsg", "bucket %d.\n", bucket);
	//LogPrint("smsg", "bucket d %d.\n", bucket);
	//LogPrint("smsg", "fileName %s.\n", fileName.c_str());

	FILE *fp;
	errno = 0;

	if (!(fp = fopen(fullpath.string().c_str(), "rb")))
	{
		LogPrint("smsg", "Error opening file: %s\nPath %s\n", strerror(errno), fullpath.string().c_str());
		
		return 1;
	}

	errno = 0;
	if (fseek(fp, token.offset, SEEK_SET) != 0)
	{
		LogPrint("smsg", "fseek, strerror: %s.\n", strerror(errno));
		
		fclose(fp);
		
		return 1;
	}

	DigitalNote::SMSG::SecureMessage smsg;
	errno = 0;
	
	if (fread(&smsg.hash[0], sizeof(uint8_t), SMSG_HDR_LEN, fp) != (size_t)SMSG_HDR_LEN)
	{
		LogPrint("smsg", "fread header failed: %s\n", strerror(errno));
		
		fclose(fp);
		
		return 1;
	}

	try
	{
		vchData.resize(SMSG_HDR_LEN + smsg.nPayload);
	}
	catch (std::exception& e)
	{	
		LogPrint("smsg", "DigitalNote::SMSG::Retrieve(): Could not resize vchData, %u, %s\n", SMSG_HDR_LEN + smsg.nPayload, e.what());
		
		return 1;
	}

	memcpy(&vchData[0], &smsg.hash[0], SMSG_HDR_LEN);
	errno = 0;
	
	if (fread(&vchData[SMSG_HDR_LEN], sizeof(uint8_t), smsg.nPayload, fp) != smsg.nPayload)
	{
		LogPrint("smsg", "fread data failed: %s. Wanted %u bytes.\n", strerror(errno), smsg.nPayload);
		
		fclose(fp);
		
		return 1;
	}
	
	fclose(fp);

	return 0;
};

int Receive(CNode* pfrom, std::vector<uint8_t>& vchData)
{
	if (fDebugSmsg)
	{
		LogPrint("smsg", "DigitalNote::SMSG::Receive().\n");
	}
	
	if (vchData.size() < 12) // nBunch4 + timestamp8
	{
		LogPrint("smsg", "Error: not enough data.\n");
		
		return 1;
	}

	uint32_t nBunch;
	int64_t bktTime;

	memcpy(&nBunch, &vchData[0], 4);
	memcpy(&bktTime, &vchData[4], 8);
	
	// check bktTime ()
	// bucket may not exist yet - will be created when messages are added
	int64_t now = GetTime();
	if (bktTime > now + SMSG_TIME_LEEWAY)
	{
		if (fDebugSmsg)
		{
			LogPrint("smsg", "bktTime > now.\n");
		}
		
		// misbehave?
		return 1;
	}
	else if (bktTime < now - SMSG_RETENTION)
	{
		if (fDebugSmsg)
		{
			LogPrint("smsg", "bktTime < now - SMSG_RETENTION.\n");
		}
		
		// misbehave?
		return 1;
	}

	std::map<int64_t, DigitalNote::SMSG::Bucket>::iterator itb;

	if (nBunch == 0 || nBunch > 500)
	{
		LogPrint("smsg", "Error: Invalid no. messages received in bunch %u, for bucket %d.\n", nBunch, bktTime);
		
		Misbehaving(pfrom->GetId(), 1);
		
		{
			LOCK(DigitalNote::SMSG::ext_cs);
			
			// -- release lock on bucket if it exists
			itb = DigitalNote::SMSG::ext_buckets.find(bktTime);
			if (itb != DigitalNote::SMSG::ext_buckets.end())
			{
				itb->second.nLockCount = 0;
			}
		}
		
		return 1;
	}

	uint32_t n = 12;

	for (uint32_t i = 0; i < nBunch; ++i)
	{
		if (vchData.size() - n < SMSG_HDR_LEN)
		{
			LogPrint("smsg", "Error: not enough data sent, n = %u.\n", n);
			
			break;
		}

		DigitalNote::SMSG::SecureMessage *psmsg = (DigitalNote::SMSG::SecureMessage*) &vchData[n];

		// v2.0.0.9 rc9 (review 4.7): nPayload comes from the peer and was never
		// checked against the buffer, so Validate() could read past its end.
		// 64-bit sum so a huge nPayload cannot wrap.
		if ((uint64_t)n + SMSG_HDR_LEN + psmsg->nPayload > vchData.size())
		{
			LogPrint("smsg", "Error: message payload runs past the end of the data, n = %u.\n", n);

			Misbehaving(pfrom->GetId(), 1);

			break;
		}

		int rv;
		if ((rv = DigitalNote::SMSG::Validate(&vchData[n], &vchData[n + SMSG_HDR_LEN], psmsg->nPayload)) != 0)
		{
			// message dropped
			if (rv == 2) // invalid proof of work
			{
				Misbehaving(pfrom->GetId(), 1);
			}
			else
			{
				Misbehaving(pfrom->GetId(), 1);
			}

			// v2.0.0.9 rc9 (review 4.7): was `continue` without advancing n, which
			// re-validated the same bytes up to nBunch times.  Stop reading the bunch.
			break;
		}
		
		{
			LOCK(DigitalNote::SMSG::ext_cs);
			
			// -- store message, but don't hash bucket
			if (DigitalNote::SMSG::Store(&vchData[n], &vchData[n + SMSG_HDR_LEN], psmsg->nPayload, false) != 0)
			{
				// message dropped
				break; // continue?
			}

			if (DigitalNote::SMSG::ScanMessage(&vchData[n], &vchData[n + SMSG_HDR_LEN], psmsg->nPayload, true) != 0)
			{
				// message recipient is not this node (or failed)
			}
		}
		
		n += SMSG_HDR_LEN + psmsg->nPayload;
	}

	{
		LOCK(DigitalNote::SMSG::ext_cs);
		
		// -- if messages have been added, bucket must exist now
		itb = DigitalNote::SMSG::ext_buckets.find(bktTime);
		if (itb == DigitalNote::SMSG::ext_buckets.end())
		{
			if (fDebugSmsg)
			{
				LogPrint("smsg", "Don't have bucket %d.\n", bktTime);
			}
			
			return 1;
		}

		itb->second.nLockCount  = 0; // this node has received data from peer, release lock
		itb->second.nLockPeerId = 0;
		itb->second.hashBucket();
	}
	
	return 0;
}

int StoreUnscanned(uint8_t *pHeader, uint8_t *pPayload, uint32_t nPayload)
{
	/*
	When the wallet is locked a copy of each received message is stored to be scanned later if wallet is unlocked
	*/

	if (fDebugSmsg)
	{
		LogPrint("smsg", "DigitalNote::SMSG::StoreUnscanned()\n");
	}
	
	if (!pHeader || !pPayload)
	{
		LogPrint("smsg", "Error: null pointer to header or payload.\n");
		
		return 1;
	}

	DigitalNote::SMSG::SecureMessage* psmsg = (DigitalNote::SMSG::SecureMessage*) pHeader;
	boost::filesystem::path pathSmsgDir;
	
	try
	{
		pathSmsgDir = GetDataDir() / "smsgStore";
		boost::filesystem::create_directory(pathSmsgDir);
	}
	catch (const boost::filesystem::filesystem_error& ex)
	{
		LogPrint("smsg", "Error: Failed to create directory %s - %s\n", pathSmsgDir.string().c_str(), ex.what());
		
		return 1;
	}

	int64_t now = GetTime();
	if (psmsg->timestamp > now + SMSG_TIME_LEEWAY)
	{
		LogPrint("smsg", "Message > now.\n");
		
		return 1;
	}
	else if (psmsg->timestamp < now - SMSG_RETENTION)
	{
		LogPrint("smsg", "Message < SMSG_RETENTION.\n");
		
		return 1;
	}

	int64_t bucket = psmsg->timestamp - (psmsg->timestamp % SMSG_BUCKET_LEN);

	std::string fileName = boost::lexical_cast<std::string>(bucket) + "_01_wl.dat";
	boost::filesystem::path fullpath = pathSmsgDir / fileName;

	FILE *fp;
	errno = 0;
	
	if (!(fp = fopen(fullpath.string().c_str(), "ab")))
	{
		LogPrint("smsg", "Error opening file: %s\n", strerror(errno));
		
		return 1;
	}

	if (fwrite(pHeader, sizeof(uint8_t), SMSG_HDR_LEN, fp) != (size_t)SMSG_HDR_LEN
		|| fwrite(pPayload, sizeof(uint8_t), nPayload, fp) != nPayload)
	{
		LogPrint("smsg", "fwrite failed: %s\n", strerror(errno));
		
		fclose(fp);
		
		return 1;
	}

	fclose(fp);

	return 0;
}

int Store(uint8_t *pHeader, uint8_t *pPayload, uint32_t nPayload, bool fUpdateBucket)
{
	if (fDebugSmsg)
	{
		LogPrint("smsg", "DigitalNote::SMSG::Store()\n");
		
		AssertLockHeld(DigitalNote::SMSG::ext_cs);
	}

	if (!pHeader || !pPayload)
	{
		return errorN(1, "null pointer to header or payload.");
	}

	DigitalNote::SMSG::SecureMessage* psmsg = (DigitalNote::SMSG::SecureMessage*) pHeader;
	long int ofs;
	boost::filesystem::path pathSmsgDir;
	
	try
	{
		pathSmsgDir = GetDataDir() / "smsgStore";
		boost::filesystem::create_directory(pathSmsgDir);
	}
	catch (const boost::filesystem::filesystem_error& ex)
	{
		return errorN(1, "Failed to create directory %s - %s.", pathSmsgDir.string().c_str(), ex.what());
	}

	int64_t now = GetTime();
	if (psmsg->timestamp > now + SMSG_TIME_LEEWAY)
	{
		LogPrint("smsg", "Message > now.\n");
		
		return 1;
	}
	else if (psmsg->timestamp < now - SMSG_RETENTION)
	{
		LogPrint("smsg", "Message < SMSG_RETENTION.\n");
		
		return 1;
	}

	int64_t bucket = psmsg->timestamp - (psmsg->timestamp % SMSG_BUCKET_LEN);

	DigitalNote::SMSG::Token token(psmsg->timestamp, pPayload, nPayload, 0);

	std::set<DigitalNote::SMSG::Token>& tokenSet = DigitalNote::SMSG::ext_buckets[bucket].setTokens;
	std::set<DigitalNote::SMSG::Token>::iterator it;
	
	it = tokenSet.find(token);
	
	if (it != tokenSet.end())
	{
		LogPrint("smsg", "Already have message.\n");
		
		if (fDebugSmsg)
		{
			LogPrint("smsg", "nPayload: %u\n", nPayload);
			LogPrint("smsg", "bucket: %d\n", bucket);
			LogPrint("smsg", "message ts: %d", token.timestamp);
			
			std::vector<uint8_t> vchShow;
			vchShow.resize(8);
			memcpy(&vchShow[0], token.sample, 8);
			
			LogPrint("smsg", " sample %s\n", ValueString(vchShow).c_str());
			
			/*
			LogPrint("smsg", "\nmessages in bucket:\n");
			
			for (it = tokenSet.begin(); it != tokenSet.end(); ++it)
			{
				LogPrint("smsg", "message ts: %d", (*it).timestamp);
				vchShow.resize(8);
				memcpy(&vchShow[0], (*it).sample, 8);
				LogPrint("smsg", " sample %s\n", ValueString(vchShow).c_str());
			};
			*/
		}
		
		return 1;
	}

	std::string fileName = boost::lexical_cast<std::string>(bucket) + "_01.dat";
	boost::filesystem::path fullpath = pathSmsgDir / fileName;

	FILE *fp;
	errno = 0;
	
	if (!(fp = fopen(fullpath.string().c_str(), "ab")))
	{
		return errorN(1, "fopen failed: %s.", strerror(errno));
	}

	// -- on windows ftell will always return 0 after fopen(ab), call fseek to set.
	errno = 0;
	if (fseek(fp, 0, SEEK_END) != 0)
	{
		return errorN(1, "fseek failed: %s.", strerror(errno));
	}

	ofs = ftell(fp);

	if (fwrite(pHeader, sizeof(uint8_t), SMSG_HDR_LEN, fp) != (size_t)SMSG_HDR_LEN
		|| fwrite(pPayload, sizeof(uint8_t), nPayload, fp) != nPayload)
	{
		fclose(fp);
		
		return errorN(1, "fwrite failed: %s.", strerror(errno));
	}

	fclose(fp);

	token.offset = ofs;

	//LogPrint("smsg", "token.offset: %d\n", token.offset); // DEBUG
	tokenSet.insert(token);

	if (fUpdateBucket)
	{
		DigitalNote::SMSG::ext_buckets[bucket].hashBucket();
	}
	
	if (fDebugSmsg)
	{
		LogPrint("smsg", "SecureMsg added to bucket %d.\n", bucket);
	}
	
	return 0;
}

int Store(DigitalNote::SMSG::SecureMessage& smsg, bool fUpdateBucket)
{
	return DigitalNote::SMSG::Store(&smsg.hash[0], smsg.pPayload, smsg.nPayload, fUpdateBucket);
}

int Validate(uint8_t *pHeader, uint8_t *pPayload, uint32_t nPayload)
{
	/*
	returns
		0 success
		1 error
		2 invalid hash
		3 checksum mismatch
		4 invalid version
		5 payload is too large
	*/
	DigitalNote::SMSG::SecureMessage *psmsg = (DigitalNote::SMSG::SecureMessage*) pHeader;

	if (psmsg->version[0] != 1)
	{
		return 4;
	}
	
	if (nPayload > SMSG_MAX_MSG_WORST)
	{
		return 5;
	}
	
	uint8_t civ[32];
	uint8_t sha256Hash[32];
	int rv = 2; // invalid
	uint32_t nonse;
	
	memcpy(&nonse, &psmsg->nonse[0], 4);

	if (fDebugSmsg)
	{
		LogPrint("smsg", "DigitalNote::SMSG::Validate() nonse %u.\n", nonse);
	}
	
	for (int i = 0; i < 32; i+=4)
	{
		memcpy(civ+i, &nonse, 4);
	}
	
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
	HMAC_CTX *ctx = HMAC_CTX_new();
#else
	HMAC_CTX *ctx = new HMAC_CTX();
	HMAC_CTX_init(ctx);
#endif

	uint32_t nBytes;
	
	if (!HMAC_Init_ex(ctx, &civ[0], 32, EVP_sha256(), NULL)
		|| !HMAC_Update(ctx, (uint8_t*) pHeader+4, SMSG_HDR_LEN-4)
		|| !HMAC_Update(ctx, (uint8_t*) pPayload, nPayload)
		|| !HMAC_Update(ctx, pPayload, nPayload)
		|| !HMAC_Final(ctx, sha256Hash, &nBytes)
		|| nBytes != 32)
	{
		if (fDebugSmsg)
		{
			LogPrint("smsg", "HMAC error.\n");
		}
		
		rv = 1; // error
	}
	else
	{
		if (sha256Hash[31] == 0
			&& sha256Hash[30] == 0
			&& (~(sha256Hash[29]) & ((1<<0) | (1<<1) | (1<<2)) ))
		{
			if (fDebugSmsg)
			{
				LogPrint("smsg", "Hash Valid.\n");
			}
			
			rv = 0; // smsg is valid
		}

		if (memcmp(psmsg->hash, sha256Hash, 4) != 0)
		{
			if (fDebugSmsg)
			{
				LogPrint("smsg", "Checksum mismatch.\n");
			}
			 
			rv = 3; // checksum mismatch
		}
	}
	
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
	HMAC_CTX_free(ctx);
#else
	HMAC_CTX_cleanup(ctx);

	delete ctx;
#endif

	return rv;
}

int SetHash(uint8_t *pHeader, uint8_t *pPayload, uint32_t nPayload)
{
	/*  proof of work and checksum

		May run in a thread, if shutdown detected, return.

		returns:
			0 success
			1 error
			2 stopped due to node shutdown

	*/

	DigitalNote::SMSG::SecureMessage* psmsg = (DigitalNote::SMSG::SecureMessage*) pHeader;

	int64_t nStart = GetTimeMillis();
	uint8_t civ[32];
	uint8_t sha256Hash[32];

	bool found = false;
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
	HMAC_CTX *ctx = HMAC_CTX_new();
#else
	HMAC_CTX *ctx = new HMAC_CTX();
	HMAC_CTX_init(ctx);
#endif

	uint32_t nonse = 0;

	//CBigNum bnTarget(2);
	//bnTarget = bnTarget.pow(256 - 40);

	// -- break for HMAC_CTX_cleanup
	for (;;)
	{
		if (!DigitalNote::SMSG::ext_enabled)
		{
			break;
		}
		
		//psmsg->timestamp = GetTime();
		//memcpy(&psmsg->timestamp, &now, 8);
		memcpy(&psmsg->nonse[0], &nonse, 4);

		for (int i = 0; i < 32; i += 4)
		{
			memcpy(civ+i, &nonse, 4);
		}
		
		uint32_t nBytes;
		
		if (!HMAC_Init_ex(ctx, &civ[0], 32, EVP_sha256(), NULL)
			|| !HMAC_Update(ctx, (uint8_t*) pHeader+4, SMSG_HDR_LEN-4)
			|| !HMAC_Update(ctx, (uint8_t*) pPayload, nPayload)
			|| !HMAC_Update(ctx, pPayload, nPayload)
			|| !HMAC_Final(ctx, sha256Hash, &nBytes)
			//|| !HMAC_Final(ctx, &vchHash[0], &nBytes)
			|| nBytes != 32)
		{
			break;
		}
		/*
		if (CBigNum(vchHash) <= bnTarget)
		{
			found = true;
			if (fDebugSmsg)
				LogPrint("smsg", "Match %u\n", nonse);
			break;
		};
		*/

		if (sha256Hash[31] == 0
			&& sha256Hash[30] == 0
			&& (~(sha256Hash[29]) & ((1<<0) | (1<<1) | (1<<2)) ))
		//	&& sha256Hash[29] == 0)
		{
			found = true;
			
			//if (fDebugSmsg)
			//{
			//	LogPrint("smsg", "Match %u\n", nonse);
			//}
			
			break;
		}
		
		if (nonse >= 4294967295U)
		{
			if (fDebugSmsg)
			{
				LogPrint("smsg", "No match %u\n", nonse);
			}
			
			break;
		}
		
		nonse++;
	}

#if OPENSSL_VERSION_NUMBER >= 0x10100000L
	HMAC_CTX_free(ctx);
#else
	HMAC_CTX_cleanup(ctx);
	
	delete ctx;
#endif
	
	if (!DigitalNote::SMSG::ext_enabled)
	{
		if (fDebugSmsg)
		{
			LogPrint("smsg", "DigitalNote::SMSG::SetHash() stopped, shutdown detected.\n");
		}
		
		return 2;
	}

	if (!found)
	{
		if (fDebugSmsg)
		{
			LogPrint("smsg", "DigitalNote::SMSG::SetHash() failed, took %d ms, nonse %u\n", GetTimeMillis() - nStart, nonse);
		}
		
		return 1;
	}

	memcpy(psmsg->hash, sha256Hash, 4);
	//memcpy(psmsg->hash, &vchHash[0], 4);

	if (fDebugSmsg)
	{
		LogPrint("smsg", "DigitalNote::SMSG::SetHash() took %d ms, nonse %u\n", GetTimeMillis() - nStart, nonse);
	}
	
	return 0;	
}

int Encrypt(DigitalNote::SMSG::SecureMessage &smsg, const std::string &addressFrom, const std::string &addressTo, const std::string &message)
{
	/* Create a secure message

		Using similar method to bitmessage.
		If bitmessage is secure this should be too.
		https://bitmessage.org/wiki/Encryption

		Some differences:
		bitmessage seems to use curve sect283r1
		*coin addresses use secp256k1

		returns
			2       message is too long.
			3       addressFrom is invalid.
			4       addressTo is invalid.
			5       Could not get public key for addressTo.
			6       ECDH_compute_key failed
			7       Could not get private key for addressFrom.
			8       Could not allocate memory.
			9       Could not compress message data.
			10      Could not generate MAC.
			11      Encrypt failed.
	*/

	if (fDebugSmsg)
	{
		LogPrint("smsg", "DigitalNote::SMSG::Encrypt(%s, %s, ...)\n", addressFrom.c_str(), addressTo.c_str());
	}
	
	if (message.size() > SMSG_MAX_MSG_BYTES)
	{
		return errorN(2, "%s: Message is too long, %u.", __func__, message.size());
	}

	smsg.version[0] = 1;
	smsg.version[1] = 1;
	smsg.timestamp = GetTime();
	
	bool fSendAnonymous;
	CDigitalNoteAddress coinAddrFrom;
	CKeyID ckidFrom;
	CKey keyFrom;

	if (addressFrom.compare("anon") == 0)
	{
		fSendAnonymous = true;
	}
	else
	{
		fSendAnonymous = false;

		if (!coinAddrFrom.SetString(addressFrom))
		{
			return errorN(3, "%s: addressFrom is not valid.", __func__);
		}

		if (!coinAddrFrom.GetKeyID(ckidFrom))
		{
			return errorN(4, "%s: coinAddrFrom.GetKeyID failed: %s.", __func__, coinAddrFrom.ToString().c_str());
		}
	}
	
	CDigitalNoteAddress coinAddrDest;
	CKeyID ckidDest;

	if (!coinAddrDest.SetString(addressTo))
	{
		return errorN(4, "%s: addressTo is not valid.", __func__);
	}

	if (!coinAddrDest.GetKeyID(ckidDest))
	{
		return errorN(4, "%s: coinAddrDest.GetKeyID failed: %s.", __func__, coinAddrDest.ToString().c_str());
	}

	// -- public key K is the destination address
	CPubKey cpkDestK;
	
	if (DigitalNote::SMSG::GetStoredKey(ckidDest, cpkDestK) != 0
		&& DigitalNote::SMSG::GetLocalKey(ckidDest, cpkDestK) != 0) // maybe it's a local key (outbox?)
	{
		return errorN(5, "%s: Could not get public key for destination address.", __func__);
	}

	// -- Generate 16 random bytes as IV.
	RandAddSeedPerfmon();
	RAND_bytes(&smsg.iv[0], 16);
	
	// -- Generate a new random EC key pair with private key called r and public key called R.
	CKey keyR;
	keyR.MakeNewKey(true); // make compressed key

	CECKey ecKeyR;
	ecKeyR.SetSecretBytes(keyR.begin());

	// -- Do an EC point multiply with public key K and private key r. This gives you public key P.
	CECKey ecKeyK;
	
	if (!ecKeyK.SetPubKey(cpkDestK.begin(), cpkDestK.size()))
	{
		// address to is invalid
		return errorN(4, "%s: Could not set pubkey for K: %s.", __func__, HexStr(cpkDestK).c_str());
	}

	std::vector<uint8_t> vchP;
	vchP.resize(32);
	
	EC_KEY *pkeyr = ecKeyR.GetECKey();
	EC_KEY *pkeyK = ecKeyK.GetECKey();

	// always seems to be 32, worth checking?
	//int field_size = EC_GROUP_get_degree(EC_KEY_get0_group(pkeyr));
	//int secret_len = (field_size+7)/8;
	//LogPrint("smsg", "secret_len %d.\n", secret_len);

	// -- ECDH_compute_key returns the same P if fed compressed or uncompressed public keys
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
	EC_KEY_set_method(pkeyr, EC_KEY_OpenSSL());
#else
	ECDH_set_method(pkeyr, ECDH_OpenSSL());
#endif

	int lenP = ECDH_compute_key(&vchP[0], 32, EC_KEY_get0_public_key(pkeyK), pkeyr, NULL);

	if (lenP != 32)
	{
		return errorN(6, "%s: ECDH_compute_key failed, lenP: %d.", __func__, lenP);
	}

	CPubKey cpkR = keyR.GetPubKey();
	
	if (!cpkR.IsValid() || !cpkR.IsCompressed())
	{
		return errorN(1, "%s: Could not get public key for key R.", __func__);
	}

	memcpy(smsg.cpkR, cpkR.begin(), 33);

	// Use public key P and calculate the SHA512 hash H.
	// The first 32 bytes of H are called key_e and the last 32 bytes are called key_m.
	std::vector<uint8_t> vchHashed;
	vchHashed.resize(64); // 512
	SHA512(&vchP[0], vchP.size(), (uint8_t*)&vchHashed[0]);
	
	std::vector<uint8_t> key_e(&vchHashed[0], &vchHashed[0]+32);
	std::vector<uint8_t> key_m(&vchHashed[32], &vchHashed[32]+32);


	std::vector<uint8_t> vchPayload;
	std::vector<uint8_t> vchCompressed;
	uint8_t *pMsgData;
	uint32_t lenMsgData;

	uint32_t lenMsg = message.size();
	if (lenMsg > 128)
	{
		// -- only compress if over 128 bytes
		int worstCase = LZ4_compressBound(message.size());
		
		try
		{
			vchCompressed.resize(worstCase);
		}
		catch (std::exception& e)
		{
			return errorN(8, "%s: vchCompressed.resize %u threw: %s.", __func__, worstCase, e.what());
		}

		int lenComp = LZ4_compress((char*)message.c_str(), (char*)&vchCompressed[0], lenMsg);
		
		if (lenComp < 1)
		{
			return errorN(9, "%s: Could not compress message data.", __func__);
		}

		pMsgData = &vchCompressed[0];
		lenMsgData = lenComp;
	}
	else
	{
		// -- no compression
		pMsgData = (uint8_t*)message.c_str();
		lenMsgData = lenMsg;
	}

	if (fSendAnonymous)
	{
		try
		{
			vchPayload.resize(9 + lenMsgData);
		}
		catch (std::exception& e)
		{
			return errorN(8, "%s: vchPayload.resize %u threw: %s.", __func__, 9 + lenMsgData, e.what());
		}

		memcpy(&vchPayload[9], pMsgData, lenMsgData);

		vchPayload[0] = 250; // id as anonymous message
		
		// -- next 4 bytes are unused - there to ensure encrypted payload always > 8 bytes
		memcpy(&vchPayload[5], &lenMsg, 4); // length of uncompressed plain text
	}
	else
	{
		try
		{
			vchPayload.resize(SMSG_PL_HDR_LEN + lenMsgData);
		}
		catch (std::exception& e)
		{
			return errorN(8, "%s: vchPayload.resize %u threw: %s.", __func__, SMSG_PL_HDR_LEN + lenMsgData, e.what());
		}

		memcpy(&vchPayload[SMSG_PL_HDR_LEN], pMsgData, lenMsgData);
		
		// -- compact signature proves ownership of from address and allows the public key to be recovered, recipient can always reply.
		if (!pwalletMain->GetKey(ckidFrom, keyFrom))
		{
			return errorN(7, "%s: Could not get private key for addressFrom.", __func__);
		}

		// -- sign the plaintext
		std::vector<uint8_t> vchSignature;
		vchSignature.resize(65);
		keyFrom.SignCompact(Hash(message.begin(), message.end()), vchSignature);

		// -- Save some bytes by sending address raw
		vchPayload[0] = (static_cast<DigitalNote::SMSG::CDigitalNoteAddress_B*>(&coinAddrFrom))->getVersion(); // vchPayload[0] = coinAddrDest.nVersion;
		memcpy(&vchPayload[1], (static_cast<DigitalNote::SMSG::CKeyID_B*>(&ckidFrom))->GetPPN(), 20); // memcpy(&vchPayload[1], ckidDest.pn, 20);

		memcpy(&vchPayload[1+20], &vchSignature[0], vchSignature.size());
		memcpy(&vchPayload[1+20+65], &lenMsg, 4); // length of uncompressed plain text
	}

	DigitalNote::SMSG::Crypter crypter;
	crypter.SetKey(key_e, smsg.iv);
	std::vector<uint8_t> vchCiphertext;

	if (!crypter.Encrypt(&vchPayload[0], vchPayload.size(), vchCiphertext))
	{
		return errorN(11, "%s: crypter.Encrypt failed.", __func__);
	}

	try
	{
		smsg.pPayload = new uint8_t[vchCiphertext.size()];
	}
	catch (std::exception& e)
	{
		return errorN(8, "%s: Could not allocate pPayload, exception: %s.", __func__, e.what());
	}

	memcpy(smsg.pPayload, &vchCiphertext[0], vchCiphertext.size());
	
	smsg.nPayload = vchCiphertext.size();

	// Calculate a 32 byte MAC with HMACSHA256, using key_m as salt
	// Message authentication code, (hash of timestamp + destination + payload)
	bool fHmacOk = true;
	uint32_t nBytes = 32;

#if OPENSSL_VERSION_NUMBER >= 0x10100000L
	HMAC_CTX *ctx = HMAC_CTX_new();
#else
	HMAC_CTX *ctx = new HMAC_CTX();
	HMAC_CTX_init(ctx);
#endif

	if (!HMAC_Init_ex(ctx, &key_m[0], 32, EVP_sha256(), NULL)
		|| !HMAC_Update(ctx, (uint8_t*) &smsg.timestamp, sizeof(smsg.timestamp))
		|| !HMAC_Update(ctx, &vchCiphertext[0], vchCiphertext.size())
		|| !HMAC_Final(ctx, smsg.mac, &nBytes)
		|| nBytes != 32)	
	{
		fHmacOk = false;
	}
	
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
	HMAC_CTX_free(ctx);
#else
	HMAC_CTX_cleanup(ctx);

	delete ctx;
#endif

	if (!fHmacOk)
	{
		return errorN(10, "%s: Could not generate MAC.", __func__);
	}

	return 0;
}

int Send(std::string &addressFrom, std::string &addressTo, std::string &message, std::string &sError)
{
	/* Encrypt secure message, and place it on the network
		Make an outbox copy encrypted to addressFrom (the sender address the user
		picked; first owned address only as the fallback for an anon send), and
		place the message in the send queue db
		proof of work thread will pick up messages from  send queue db

	*/

	if (fDebugSmsg)
	{
		LogPrint("smsg", "DigitalNote::SMSG::Send(%s, %s, ...)\n", addressFrom.c_str(), addressTo.c_str());
	}

	if (pwalletMain->IsLocked())
	{
		sError = "Wallet is locked, wallet must be unlocked to send and recieve messages.";
		
		LogPrint("smsg", "Wallet is locked, wallet must be unlocked to send and recieve messages.\n");
		
		return 1;
	}

	// v2.0.0.9 rc12: a staking-only unlock does not allow sending (same rule as
	// EnsureWalletIsUnlocked in rpcwallet.cpp).
	if (fWalletUnlockStakingOnly)
	{
		sError = "Wallet is unlocked for staking only.";
		
		LogPrint("smsg", "Wallet is unlocked for staking only.\n");
		
		return 1;
	}

	if (message.size() > SMSG_MAX_MSG_BYTES)
	{
		std::ostringstream oss;
		
		oss << message.size() << " > " << SMSG_MAX_MSG_BYTES;
		sError = "Message is too long, " + oss.str();
		
		LogPrint("smsg", "Message is too long, %u.\n", message.size());
		
		return 1;
	}

	int rv;
	DigitalNote::SMSG::SecureMessage smsg;

	if ((rv = DigitalNote::SMSG::Encrypt(smsg, addressFrom, addressTo, message)) != 0)
	{
		LogPrint("smsg", "DigitalNote::SMSG::Send(), encrypt for recipient failed.\n");

		switch(rv)
		{
			case 2:  sError = "Message is too long.";						break;
			case 3:  sError = "Invalid addressFrom.";						break;
			case 4:  sError = "Invalid addressTo.";							break;
			case 5:  sError = "Could not get public key for addressTo.";	break;
			case 6:  sError = "ECDH_compute_key failed.";					break;
			case 7:  sError = "Could not get private key for addressFrom.";	break;
			case 8:  sError = "Could not allocate memory.";					break;
			case 9:  sError = "Could not compress message data.";			break;
			case 10: sError = "Could not generate MAC.";					break;
			case 11: sError = "Encrypt failed.";							break;
			default: sError = "Unspecified Error.";							break;
		}

		return rv;
	}

	// -- Place message in send queue, proof of work will happen in a thread.
	std::string sPrefix("qm");
	
	uint8_t chKey[18];
	memcpy(&chKey[0], sPrefix.data(), 2);

	uint8_t *p = (uint8_t *)&smsg.timestamp;
	
	for(int i = 0; i < 9; i++)
	{
		chKey[i+2] = p[i];
	}
	
	memcpy(&chKey[10], smsg.pPayload, 8);

	DigitalNote::SMSG::Stored smsgSQ;

	smsgSQ.timeReceived = GetTime();
	smsgSQ.sAddrTo	= addressTo;

	try
	{
		smsgSQ.vchMessage.resize(SMSG_HDR_LEN + smsg.nPayload);
	}
	catch (std::exception& e)
	{
		LogPrint("smsg", "smsgSQ.vchMessage.resize %u threw: %s.\n", SMSG_HDR_LEN + smsg.nPayload, e.what());
		
		sError = "Could not allocate memory.";
		
		return 8;
	}

	memcpy(&smsgSQ.vchMessage[0], &smsg.hash[0], SMSG_HDR_LEN);
	memcpy(&smsgSQ.vchMessage[SMSG_HDR_LEN], smsg.pPayload, smsg.nPayload);

	{
		LOCK(DigitalNote::SMSG::ext_cs_db);
		
		DigitalNote::SMSG::DB dbSendQueue;
		
		if (dbSendQueue.Open("cw"))
		{
			dbSendQueue.WriteSmesg(chKey, smsgSQ);
			//NotifySecMsgSendQueueChanged(smsgOutbox);
		}
	}

	// TODO: only update outbox when proof of work thread is done.

	// for outbox create a copy encrypted for owned address
	// if the wallet is encrypted private key needed to decrypt will be unavailable
	
	if (fDebugSmsg)
	{
		LogPrint("smsg", "Encrypting message for outbox.\n");
	}
	
	// v2.0.0.9 FINDING-2026-006: encrypt the sender's own outbox copy with the
	// USER-SELECTED sending address (addressFrom), not "the first owned address in
	// mapAddressBook".
	//
	// The old code grabbed the first IsMine entry in the address book as the outbox
	// key.  That entry is effectively random per wallet (map ordering / what's in the
	// book) and was only format-checked (SetString), never checked for a retrievable
	// CKeyID.  If the first owned entry was a stealth/keyless/watch-only address,
	// Encrypt() failed (err 4 at the GetKeyID call) OR the copy was stored encrypted
	// to an address the wallet cannot Decrypt() with -- so the message model's
	// Decrypt(sAddrOutbox) at load time failed and the SENT list showed blank.  The
	// recipient copy was unaffected, so the message "sent" fine but never appeared in
	// the sender's own Messages tab -- and only on wallets whose first owned address
	// wasn't SMSG-encryptable, which looked random.
	//
	// addressFrom is the correct key: it is the address the user chose to send from,
	// it is guaranteed owned, and it was just proven SMSG-encryptable a few lines
	// above (the recipient copy via Encrypt(smsg, addressFrom, addressTo, ...)
	// succeeded).  Using it makes the sender copy round-trip in the normal case.
	// (v2.0.0.9 rc9 note, review 2 3.#8: not a strict guarantee -- e.g. an
	// uncompressed from-key may pass the send and still fail the outbox copy;
	// untested.)
	std::string addressOutbox = "None";
	CDigitalNoteAddress coinAddrOutbox;

	// Primary: the sender address the user picked.
	if (!addressFrom.empty() && addressFrom != "anon"
		&& coinAddrOutbox.SetString(addressFrom) && coinAddrOutbox.IsValid()
		&& IsMine(*pwalletMain, coinAddrOutbox.Get()))
	{
		addressOutbox = addressFrom;
	}
	else
	{
		// Fallback (e.g. an anonymous/"anon" send with no usable from-address):
		// first owned address that both parses and is IsMine.  Retained so anon
		// sends still get an outbox copy where possible.
		for(const pairAddressBook_t& entry : pwalletMain->mapAddressBook)
		{
			if (!IsMine(*pwalletMain, entry.first))
			{
				continue;
			}

			const CDigitalNoteAddress& address = entry.first;
			std::string sCandidate = address.ToString();

			if (!coinAddrOutbox.SetString(sCandidate)) // test valid
			{
				continue;
			}

			addressOutbox = sCandidate;

			break;
		}
	}

	if (addressOutbox == "None")
	{
		// The message WAS sent (the recipient copy above succeeded); we simply could
		// not store a sender-side copy, so it won't appear in this wallet's Sent
		// list.  This is NOT a send failure -- do NOT set sError here: the QT caller
		// treats a non-empty sError together with a non-zero Send() return as
		// "Send failed", and this path still returns 0 (success).  Log it clearly
		// (default level, not the smsg-only category) so it is discoverable without
		// misreporting a successful send.  With the addressFrom primary above this
		// is now only reachable for an "anon" send from a wallet with no usable
		// owned address.
		LogPrintf("DigitalNote::SMSG::Send() : message sent, but no usable owned "
				  "address was available to encrypt the outbox copy; it will not "
				  "appear in this wallet's Sent list (FINDING-2026-006).\n");
	}
	else
	{
		if (fDebugSmsg)
		{
			LogPrint("smsg", "Encrypting a copy for outbox, using address %s\n", addressOutbox.c_str());
		}
		
		DigitalNote::SMSG::SecureMessage smsgForOutbox;
		if ((rv = DigitalNote::SMSG::Encrypt(smsgForOutbox, addressFrom, addressOutbox, message)) != 0)
		{
			LogPrint("smsg", "DigitalNote::SMSG::Send(), encrypt for outbox failed, %d.\n", rv);
		}
		else
		{
			// -- save sent message to db
			std::string sPrefix("sm");
			
			uint8_t chKey[18];
			memcpy(&chKey[0], sPrefix.data(), 2);
			memcpy(&chKey[2], &smsgForOutbox.timestamp, 8);
			memcpy(&chKey[10], &smsgForOutbox.pPayload, 8);   // sample

			DigitalNote::SMSG::Stored smsgOutbox;

			smsgOutbox.timeReceived = GetTime();
			smsgOutbox.sAddrTo = addressTo;
			smsgOutbox.sAddrOutbox = addressOutbox;

			try
			{
				smsgOutbox.vchMessage.resize(SMSG_HDR_LEN + smsgForOutbox.nPayload);
			}
			catch (std::exception& e)
			{	
				LogPrint("smsg", "smsgOutbox.vchMessage.resize %u threw: %s.\n", SMSG_HDR_LEN + smsgForOutbox.nPayload, e.what());
				
				sError = "Could not allocate memory.";
				
				return 8;
			}
			
			memcpy(&smsgOutbox.vchMessage[0], &smsgForOutbox.hash[0], SMSG_HDR_LEN);
			memcpy(&smsgOutbox.vchMessage[SMSG_HDR_LEN], smsgForOutbox.pPayload, smsgForOutbox.nPayload);

			{
				LOCK(DigitalNote::SMSG::ext_cs_db);
				
				DigitalNote::SMSG::DB dbSent;

				if (dbSent.Open("cw"))
				{
					dbSent.WriteSmesg(chKey, smsgOutbox);
					
					DigitalNote::SMSG::ext_signal_NotifyOutboxChanged(smsgOutbox);

					LogPrint("webwallet", "webwallet: Sending update message out update to webwallet \n");

					char cbuf[256];
					json_spirit::Object messageObject;
					messageObject.push_back(json_spirit::Pair("received", getTimeString(smsgOutbox.timeReceived, cbuf, sizeof(cbuf))));
					messageObject.push_back(json_spirit::Pair("from", addressFrom));
					messageObject.push_back(json_spirit::Pair("to", addressTo));
					messageObject.push_back(json_spirit::Pair("text", message));

					json_spirit::Object payload;
					
					payload.push_back(json_spirit::Pair("type", "messagesOut"));
					payload.push_back(json_spirit::Pair("data", messageObject));
					
					DigitalNote::SMSG::ext_signal_NotifyOutboxChangedJson(payload);

					LogPrint("webwallet", "webwallet: Finished sending update message out update to webwallet \n");
				}
			}
		}
	}

	if (fDebugSmsg)
	{
		LogPrint("smsg", "Secure message queued for sending to %s.\n", addressTo.c_str());
	}
	
	return 0;
}

int Decrypt(bool fTestOnly, std::string &address, uint8_t *pHeader, uint8_t *pPayload, uint32_t nPayload, DigitalNote::SMSG::Message &msg)
{
	/* Decrypt secure message

		address is the owned address to decrypt with.

		validate first in DigitalNote::SMSG::Validate

		returns
			1       Error
			2       Unknown version number
			3       Decrypt address is not valid.
			8       Could not allocate memory
	*/

	if (fDebugSmsg)
	{
		LogPrint("smsg", "%s: using %s, testonly %d.\n", __func__, address.c_str(), fTestOnly);
	}
	
	if (!pHeader || !pPayload)
	{
		return errorN(1, "%s: null pointer to header or payload.", __func__);
	}

	DigitalNote::SMSG::SecureMessage* psmsg = (DigitalNote::SMSG::SecureMessage*) pHeader;
	
	if (psmsg->version[0] != 1)
	{
		return errorN(2, "%s: Unknown version number.", __func__);
	}

	// -- Fetch private key k, used to decrypt
	CDigitalNoteAddress coinAddrDest;
	CKeyID ckidDest;
	CKey keyDest;
	
	if (!coinAddrDest.SetString(address))
	{
		return errorN(3, "%s: Address is not valid.", __func__);
	}
	
	if (!coinAddrDest.GetKeyID(ckidDest))
	{
		return errorN(3, "%s: coinAddrDest.GetKeyID failed: %s.", __func__, coinAddrDest.ToString().c_str());
	}
	
	if (!pwalletMain->GetKey(ckidDest, keyDest))
	{
		return errorN(3, "%s: Could not get private key for addressDest.", __func__);
	}

	CPubKey cpkR(psmsg->cpkR, psmsg->cpkR+33);
	if (!cpkR.IsValid())
	{
		return errorN(1, "%s: Could not get pubkey for key R.", __func__);
	}

	CECKey ecKeyR;
	if (!ecKeyR.SetPubKey(cpkR.begin(), cpkR.size()))
	{
		return errorN(1, "%s: Could not set pubkey for key R: %s.", __func__, HexStr(cpkR).c_str());
	}

	CECKey ecKeyDest;
	ecKeyDest.SetSecretBytes(keyDest.begin());

	// -- Do an EC point multiply with private key k and public key R. This gives you public key P.
	std::vector<uint8_t> vchP;
	vchP.resize(32);
	
	EC_KEY* pkeyk = ecKeyDest.GetECKey();
	EC_KEY* pkeyR = ecKeyR.GetECKey();

#if OPENSSL_VERSION_NUMBER >= 0x10100000L
	EC_KEY_set_method(pkeyk, EC_KEY_OpenSSL());
#else
	ECDH_set_method(pkeyk, ECDH_OpenSSL());
#endif

	int lenPdec = ECDH_compute_key(&vchP[0], 32, EC_KEY_get0_public_key(pkeyR), pkeyk, NULL);

	if (lenPdec != 32)
	{
		return errorN(1, "%s: ECDH_compute_key failed, lenPdec: %d.", __func__, lenPdec);
	}

	// Use public key P to calculate the SHA512 hash H.
	// The first 32 bytes of H are called key_e and the last 32 bytes are called key_m.
	std::vector<uint8_t> vchHashedDec;
	vchHashedDec.resize(64); // 512 bits

	SHA512(&vchP[0], vchP.size(), (uint8_t*)&vchHashedDec[0]);

	std::vector<uint8_t> key_e(&vchHashedDec[0], &vchHashedDec[0]+32);
	std::vector<uint8_t> key_m(&vchHashedDec[32], &vchHashedDec[32]+32);

	// -- Message authentication code, (hash of timestamp + destination + payload)
	uint8_t MAC[32];
	bool fHmacOk = true;
	uint32_t nBytes = 32;

#if OPENSSL_VERSION_NUMBER >= 0x10100000L
	HMAC_CTX *ctx = HMAC_CTX_new();
#else
	HMAC_CTX *ctx = new HMAC_CTX();
	HMAC_CTX_init(ctx);
#endif

	if (!HMAC_Init_ex(ctx, &key_m[0], 32, EVP_sha256(), NULL)
		|| !HMAC_Update(ctx, (uint8_t*) &psmsg->timestamp, sizeof(psmsg->timestamp))
		|| !HMAC_Update(ctx, pPayload, nPayload)
		|| !HMAC_Final(ctx, MAC, &nBytes)
		|| nBytes != 32)
	{
		fHmacOk = false;
	}
	
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
	HMAC_CTX_free(ctx);
#else
	HMAC_CTX_cleanup(ctx);
	
	delete ctx;
#endif

	if (!fHmacOk)
	{
		return errorN(1, "%s: Could not generate MAC.", __func__);
	}

	if (memcmp(MAC, psmsg->mac, 32) != 0)
	{
		if (fDebugSmsg)
		{
			LogPrint("smsg", "MAC does not match.\n"); // expected if message is not to address on node
		}
		
		return 1;
	}

	if (fTestOnly)
	{
		return 0;
	}
	
	DigitalNote::SMSG::Crypter crypter;
	
	crypter.SetKey(key_e, psmsg->iv);
	
	std::vector<uint8_t> vchPayload;
	if (!crypter.Decrypt(pPayload, nPayload, vchPayload))
	{
		return errorN(1, "%s: Decrypt failed.", __func__);
	}

	msg.timestamp = psmsg->timestamp;
	
	uint32_t lenData;
	uint32_t lenPlain;
	uint8_t* pMsgData;
	bool fFromAnonymous;
	
	// v2.0.0.9 rc12: the shortest payload is the 9-byte anon header
	if (vchPayload.size() < 9)
	{
		return errorN(1, "%s: Payload is too short, %u.", __func__, vchPayload.size());
	}
	
	if ((uint32_t)vchPayload[0] == 250)
	{
		fFromAnonymous = true;
		
		lenData = vchPayload.size() - (9);
		
		memcpy(&lenPlain, &vchPayload[5], 4);
		
		pMsgData = &vchPayload[9];
	}
	else
	{
		fFromAnonymous = false;
		
		// v2.0.0.9 rc12: a payload with a sender carries the full payload header
		if (vchPayload.size() < SMSG_PL_HDR_LEN)
		{
			return errorN(1, "%s: Payload is too short, %u.", __func__, vchPayload.size());
		}
		
		lenData = vchPayload.size() - (SMSG_PL_HDR_LEN);
		
		memcpy(&lenPlain, &vchPayload[1+20+65], 4);
		
		pMsgData = &vchPayload[SMSG_PL_HDR_LEN];
	}

	// v2.0.0.9 rc12: check the lengths from the payload before using them.
	// Encrypt() sends text over 128 bytes compressed and shorter text as is.
	if (lenPlain > SMSG_MAX_MSG_BYTES
		|| (lenPlain > 128 ? lenData > SMSG_MAX_MSG_WORST : lenData != lenPlain))
	{
		return errorN(1, "%s: Payload lengths are not valid, %u %u.", __func__, lenPlain, lenData);
	}

	try
	{
		msg.vchMessage.resize(lenPlain + 1);
	}
	catch (std::exception& e)
	{
		return errorN(8, "%s: msg.vchMessage.resize %u threw: %s.", __func__, lenPlain + 1, e.what());
	}

	if (lenPlain > 128)
	{
		// -- decompress
		if (LZ4_decompress_safe((char*) pMsgData, (char*) &msg.vchMessage[0], lenData, lenPlain) != (int) lenPlain)
		{
			return errorN(1, "%s: Could not decompress message data.", __func__);
		}
	}
	else
	{
		// -- plaintext
		memcpy(&msg.vchMessage[0], pMsgData, lenPlain);
	}

	msg.vchMessage[lenPlain] = '\0';

	if (fFromAnonymous)
	{
		// -- Anonymous sender
		msg.sFromAddress = "anon";
	}
	else
	{
		std::vector<uint8_t> vchUint160;
		vchUint160.resize(20);

		memcpy(&vchUint160[0], &vchPayload[1], 20);

		uint160 ui160(vchUint160);
		CKeyID ckidFrom(ui160);

		CDigitalNoteAddress coinAddrFrom;
		
		coinAddrFrom.Set(ckidFrom);
		
		if (!coinAddrFrom.IsValid())
		{
			return errorN(1, "%s: From Address is invalid.", __func__);
		}

		std::vector<uint8_t> vchSig;
		vchSig.resize(65);

		memcpy(&vchSig[0], &vchPayload[1+20], 65);

		CPubKey cpkFromSig;
		
		cpkFromSig.RecoverCompact(Hash(msg.vchMessage.begin(), msg.vchMessage.end()-1), vchSig);
		
		if (!cpkFromSig.IsValid())
		{
			return errorN(1, "%s: Signature validation failed.", __func__);
		}

		// -- get address for the compressed public key
		CDigitalNoteAddress coinAddrFromSig;
		
		coinAddrFromSig.Set(cpkFromSig.GetID());

		if (!(coinAddrFrom == coinAddrFromSig))
		{
			return errorN(1, "%s: Signature validation failed.", __func__);
		}

		int rv = 5;
		try
		{
			rv = DigitalNote::SMSG::InsertAddress(ckidFrom, cpkFromSig);
		}
		catch (std::exception& e)
		{
			LogPrint("smsg", "DigitalNote::SMSG::InsertAddress(), exception: %s.\n", e.what());
			
			//return 1;
		}

		switch(rv)
		{
			case 0:
				LogPrint("smsg", "Sender public key added to db.\n");
				break;
			
			case 4:
				LogPrint("smsg", "Sender public key already in db.\n");
				break;
			
			default:
				LogPrint("smsg", "Error adding sender public key to db.\n");
				break;
		}

		msg.sFromAddress = coinAddrFrom.ToString();
	}

	if (fDebugSmsg)
	{
		LogPrint("smsg", "Decrypted message for %s.\n", address.c_str());
	}
	
	return 0;
}

int Decrypt(bool fTestOnly, std::string &address, DigitalNote::SMSG::SecureMessage &smsg, DigitalNote::SMSG::Message &msg)
{
	return DigitalNote::SMSG::Decrypt(fTestOnly, address, &smsg.hash[0], smsg.pPayload, smsg.nPayload, msg);
}

} // namespace SMSG
} // namespace DigitalNote

