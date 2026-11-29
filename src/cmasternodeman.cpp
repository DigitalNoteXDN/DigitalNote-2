#include <atomic>   // v2.0.0.9: fRosterIncomplete (lock-free producer read)
#include "compat.h"

#include <boost/lexical_cast.hpp>

#include "main.h"
#include "cdigitalnoteaddress.h"   // v2.0.0.9: devops address in the blindness guard
#include "fork.h"   // v2.0.0.9: getDevelopersAdressForHeight (blindness guard)
#include "cblock.h"
#include "cchainparams.h"
#include "chainparams.h"
#include "mining.h"
#include "caddrman.h"
#include "cblockindex.h"
#include "cvalidationstate.h"
#include "net.h"
#include "net/cnode.h"
#include "util.h"
#include "ui_interface.h"
#include "serialize.h"
#include "enums/serialize_type.h"		// v2.0.0.9 S3.12: SER_GETHASH for the dseep dedup-cache hash
#include "hash.h"						// v2.0.0.9 S3.12: Hash() for the dseep dedup-cache key
#include "cmasternode.h"
#include "cmasternodepayments.h"
#include "cmasternodevotetracker.h"
#include "cactivemasternode.h"
#include "masternode.h"
#include "masternodeman.h"
#include "masternode_extern.h"
#include "comparevalueonly.h"
#include "main_extern.h"
#include "ctxout.h"
#include "cmnenginesigner.h"
#include "cmnenginepool.h"
#include "mnengine_extern.h"
#include "script.h"
#include "cnodestination.h"
#include "ckeyid.h"
#include "cscriptid.h"
#include "cstealthaddress.h"
#include "thread.h"
#include "cbitcoinaddress.h"  // v2.0.0.8 PB-MN-FETCH Lite: CBitcoinAddress for the rate-limit map keying in RequestMissingPayeeFromPeer

#include "cmasternodeman.h"

/** Masternode manager */
CCriticalSection cs_process_message;

CMasternodeMan::CMasternodeMan()
{
	nDsqCount = 0;
	nLastPaidHeightScannedTo = 0;
	nLastDseepCleanup = 0;
}

bool CMasternodeMan::Add(CMasternode &mn)
{
	LOCK(cs);

	if (!mn.IsEnabled())
	{
		return false;
	}

	CMasternode *pmn = Find(mn.vin);

	if (pmn == NULL)
	{
		LogPrint("masternode", "CMasternodeMan: Adding new masternode %s - %i now\n", mn.addr.ToString().c_str(), size() + 1);
		
		vMasternodes.push_back(mn);

		// v2.0.0.9 blindness guard: remember that we have held this payee, so a
		// masternode that later goes away is not mistaken for one we never knew.
		setEverKnownPayees.insert(GetScriptForDestination(mn.pubkey.GetID()));

		// v2.0.0.8 M3 patch 4: populate this newly-added MN's cache entry
		// from chain history.  Without this, MNs that join via dsee after the
		// startup PopulateLastPaidHeightCache run stay at paidHeight=0 forever
		// and get incorrectly selected as "longest-ago-paid."  See UAT-followup U3.
		//
		// RecomputeLastPaidHeight walks back up to MAX_LASTPAID_SCAN_DEPTH
		// blocks and stops at the first payment found.  For an active MN that
		// is a short walk; for a never-paid MN it is the full 50,000 block
		// reads, done here while holding cs (review 3.9 / V11, v2.0.1.0).
		// Safe to call under cs since CCriticalSection is recursive.
		CMasternode &added = vMasternodes.back();
		RecomputeLastPaidHeight(&added);

		return true;
	}

	return false;
}

void CMasternodeMan::AskForMN(CNode* pnode, CTxIn &vin)
{
	std::map<COutPoint, int64_t>::iterator i = mWeAskedForMasternodeListEntry.find(vin.prevout);

	if (i != mWeAskedForMasternodeListEntry.end())
	{
		int64_t t = (*i).second;
		
		if (GetTime() < t)
		{
			return; // we've asked recently
		}
	}

	// ask for the mnb info once from the node that sent mnp
	LogPrintf("CMasternodeMan::AskForMN - Asking node for missing entry, vin: %s\n", vin.ToString());

	pnode->PushMessage("dseg", vin);

	int64_t askAgain = GetTime() + MASTERNODE_MIN_DSEEP_SECONDS;

	mWeAskedForMasternodeListEntry[vin.prevout] = askAgain;
}

void CMasternodeMan::Check()
{
	LOCK(cs);

	for(CMasternode& mn : vMasternodes)
	{
		mn.Check();
	}
}

void CMasternodeMan::CheckAndRemove()
{
	LOCK(cs);

	Check();

	//remove inactive
	std::vector<CMasternode>::iterator it = vMasternodes.begin();
	while(it != vMasternodes.end())
	{
		if(
			(*it).activeState == CMasternode::MASTERNODE_REMOVE ||
			(*it).activeState == CMasternode::MASTERNODE_VIN_SPENT ||
			(*it).protocolVersion < nMasternodeMinProtocol
		)
		{
			LogPrint("masternode", "CMasternodeMan: Removing inactive masternode %s - %i now\n", (*it).addr.ToString().c_str(), size() - 1);
			
			it = vMasternodes.erase(it);
		}
		else
		{
			++it;
		}
	}

	// check who's asked for the masternode list
	std::map<CNetAddr, int64_t>::iterator it1 = mAskedUsForMasternodeList.begin();
	while(it1 != mAskedUsForMasternodeList.end())
	{
		if((*it1).second < GetTime())
		{
			mAskedUsForMasternodeList.erase(it1++);
		}
		else
		{
			++it1;
		}
	}

	// check who we asked for the masternode list
	it1 = mWeAskedForMasternodeList.begin();
	while(it1 != mWeAskedForMasternodeList.end())
	{
		if((*it1).second < GetTime())
		{
			mWeAskedForMasternodeList.erase(it1++);
		}
		else
		{
			++it1;
		}
	}

	// check which masternodes we've asked for
	std::map<COutPoint, int64_t>::iterator it2 = mWeAskedForMasternodeListEntry.begin();
	while(it2 != mWeAskedForMasternodeListEntry.end())
	{
		if((*it2).second < GetTime())
		{
			mWeAskedForMasternodeListEntry.erase(it2++);
		}
		else
		{
			++it2;
		}
	}
}

void CMasternodeMan::Clear()
{
	LOCK(cs);

	vMasternodes.clear();
	mAskedUsForMasternodeList.clear();
	mWeAskedForMasternodeList.clear();
	mWeAskedForMasternodeListEntry.clear();

	nDsqCount = 0;
}

int CMasternodeMan::CountEnabled(int protocolVersion)
{
	int i = 0;
	protocolVersion = protocolVersion == -1 ? masternodePayments.GetMinMasternodePaymentsProto() : protocolVersion;

	for(CMasternode& mn : vMasternodes)
	{
		mn.Check();
		
		if(mn.protocolVersion < protocolVersion || !mn.IsEnabled())
		{
			continue;
		}
		
		i++;
	}

	return i;
}

// v2.0.0.8 voted-consensus determinism fix.
//
// Deterministic, chain-derived count of masternodes eligible to vote on
// nBlockHeight.  This is the consensus-denominator counterpart of
// CountEnabled() and must be used in its place by GetCanonicalWinner.
//
// Differences from CountEnabled() -- both deliberate:
//
//  1. Eligibility is CMasternode::IsVotingEligible(nBlockHeight), a pure
//     function of committed chain state (collateral confirmation depth), not
//     IsEnabled() which depends on wall-clock ping freshness.  Two nodes
//     calling this for the same nBlockHeight get the same answer; two nodes
//     calling CountEnabled() at different instants may not.  That divergence
//     was the root cause of the voted-consensus chain fork.
//
//  2. It does NOT call mn.Check().  Check() mutates masternode state (it can
//     flip activeState on a stale ping or spent collateral) and acquires
//     cs_main -- side effects that have no place in a consensus-denominator
//     read and that made CountEnabled() time-sensitive even beyond the
//     IsEnabled() value itself.  Spent-collateral MNs are removed from
//     vMasternodes by the normal CheckAndRemove lifecycle, so skipping
//     Check() here does not admit spent collateral into the count.
//
// v2.0.0.9 (TODO 3.39 / FINDING-2026-014, option 1): NO protocol-version term.
//
// This used to skip masternodes whose mn.protocolVersion was below
// MIN_VOTING_PROTOCOL_VERSION.  That value is gossip -- the stamp of whichever
// wallet last ran 'masternode start', taken from whichever dsee THIS node last
// received -- so two nodes could hold different values for the same masternode
// and compute different denominators, thresholds and winners: a split with no
// misbehaviour.  Every other input here is committed chain data.
//
// The cost of dropping it: a masternode whose daemon cannot produce a vote
// queue (pre-62058) now counts in the denominator without ever voting, which
// raises the 3/5 bar.  Measured before deciding (2026-11-15): 0 of 20 mainnet
// masternodes below 62058, and testnet is all 62059, so today the count is
// unchanged.  Re-measure before activation -- dsee still admits entries down
// to MIN_POOL_PEER_PROTO_VERSION (62050).
//
// Note this removes ONE divergence source, not all of them: roster membership
// (vMasternodes) is itself gossip.
//
// LOCKING: vMasternodes is mutated under cs (Add, CheckAndRemove), and this
// used to iterate it with no lock at all.  LOCK2(cs_main, cs) takes cs_main
// FIRST: IsVotingEligible() reaches cs_main through GetTransaction(), and
// taking cs alone here would create a cs -> cs_main edge, the reverse of the
// canonical cs_main -> cs order (the CW5 remedy, same shape as
// GetCanonicalWinnerFromQueues).  Every caller already holds cs_main, so the
// outer lock is recursive and costs nothing; it is here so a future caller
// cannot get the order wrong.  The callers in cmasternodevotetracker.cpp hold
// voteTracker.cs as well, giving cs_main -> voteTracker.cs -> cs; nothing in
// the tree takes cs and then voteTracker.cs (checked 2026-11-15).
int CMasternodeMan::CountVotingEligible(int nBlockHeight)
{
	LOCK2(cs_main, cs);

	int i = 0;

	for(CMasternode& mn : vMasternodes)
	{
		if(!mn.IsVotingEligible(nBlockHeight))
		{
			continue;
		}

		i++;
	}

	return i;
}

int CMasternodeMan::CountMasternodesAboveProtocol(int protocolVersion)
{
	int i = 0;

	for(CMasternode& mn : vMasternodes)
	{
		mn.Check();
		
		if(mn.protocolVersion < protocolVersion || !mn.IsEnabled())
		{
			continue;
		}
		
		i++;
	}

	return i;
}

void CMasternodeMan::DsegUpdate(CNode* pnode)
{
	LOCK(cs);

	std::map<CNetAddr, int64_t>::iterator it = mWeAskedForMasternodeList.find(pnode->addr);

	if (it != mWeAskedForMasternodeList.end())
	{
		if (GetTime() < (*it).second)
		{
			LogPrintf("dseg - we already asked %s for the list; skipping...\n", pnode->addr.ToString());
			
			return;
		}
	}

	pnode->PushMessage("dseg", CTxIn());

	// v2.0.0.8 requester-side dseg retry.
	//
	// The original code always recorded askAgain = now + 3h after sending
	// a single dseg -- so if that one request was lost, the peer dropped
	// before replying, or the reply was partial, the node would not ask
	// again for THREE HOURS, starting cold and staying cold.
	//
	// Fix: choose the retry interval by whether the list is actually
	// populated.  size() == 0 means the previous dseg evidently did not
	// deliver -- retry on the short interval so the node recovers in
	// minutes.  Once the list is non-empty, use the full interval so a
	// node that synced cleanly does not re-ask peers unnecessarily.
	//
	// This is self-correcting and needs no extra state: each DsegUpdate
	// re-evaluates size() and sets the next interval accordingly.
	int64_t nRetryInterval = (this->size() == 0)
		? MASTERNODES_DSEG_RETRY_SECONDS
		: MASTERNODES_DSEG_SECONDS;

	int64_t askAgain = GetTime() + nRetryInterval;
	mWeAskedForMasternodeList[pnode->addr] = askAgain;
}

CMasternode *CMasternodeMan::Find(const CTxIn &vin)
{
	LOCK(cs);

	for(CMasternode& mn : vMasternodes)
	{
		if(mn.vin.prevout == vin.prevout)
		{
			return &mn;
		}
	}

	return NULL;
}

CMasternode* CMasternodeMan::FindOldestNotInVec(const std::vector<CTxIn> &vVins, int nMinimumAge)
{
	LOCK(cs);

	CMasternode *pOldestMasternode = NULL;

	for(CMasternode &mn : vMasternodes)
	{   
		mn.Check();
		
		if(!mn.IsEnabled())
		{
			continue;
		}
		
		if(mn.GetMasternodeInputAge() < nMinimumAge)
		{
			continue;
		}
		
		bool found = false;
		for(const CTxIn& vin : vVins)
		{
			if(mn.vin.prevout == vin.prevout)
			{   
				found = true;
				
				break;
			}
		}
		
		if(found)
		{
			continue;
		}
		
		if(pOldestMasternode == NULL || pOldestMasternode->SecondsSincePayment() < mn.SecondsSincePayment())
		{
			pOldestMasternode = &mn;
		}
	}

	return pOldestMasternode;
}

CMasternode *CMasternodeMan::FindRandom()
{
	LOCK(cs);

	if(size() == 0)
	{
		return NULL;
	}

	return &vMasternodes[GetRandInt(vMasternodes.size())];
}

CMasternode *CMasternodeMan::Find(const CPubKey &pubKeyMasternode)
{
	LOCK(cs);

	for(CMasternode& mn : vMasternodes)
	{
		if(mn.pubkey2 == pubKeyMasternode)
		{
			return &mn;
		}
	}

	return NULL;
}

CMasternode *CMasternodeMan::FindRandomNotInVec(std::vector<CTxIn> &vecToExclude, int protocolVersion)
{
	LOCK(cs);

	protocolVersion = protocolVersion == -1 ? masternodePayments.GetMinMasternodePaymentsProto() : protocolVersion;
	int nCountEnabled = CountEnabled(protocolVersion);

	LogPrintf("CMasternodeMan::FindRandomNotInVec - nCountEnabled - vecToExclude.size() %d\n", nCountEnabled - vecToExclude.size());

	if(nCountEnabled - vecToExclude.size() < 1)
	{
		return NULL;
	}

	bool found;
	int rand = GetRandInt(nCountEnabled - vecToExclude.size());

	LogPrintf("CMasternodeMan::FindRandomNotInVec - rand %d\n", rand);


	for(CMasternode &mn : vMasternodes)
	{
		if(mn.protocolVersion < protocolVersion || !mn.IsEnabled())
		{
			continue;
		}
		
		found = false;
		
		for(CTxIn &usedVin : vecToExclude)
		{
			if(mn.vin.prevout == usedVin.prevout)
			{
				found = true;
				
				break;
			}
		}
		
		if(found)
		{
			continue;
		}
		
		if(--rand < 1)
		{
			return &mn;
		}
	}

	return NULL;
}

CMasternode* CMasternodeMan::GetCurrentMasterNode(int mod, int64_t nBlockHeight, int minProtocol)
{
	unsigned int score = 0;
	CMasternode* winner = NULL;

	// scan for winner
	for(CMasternode& mn : vMasternodes)
	{
		mn.Check();
		
		if(mn.protocolVersion < minProtocol || !mn.IsEnabled())
		{
			continue;
		}
		
		// calculate the score for each masternode
		uint256 n = mn.CalculateScore(mod, nBlockHeight);
		unsigned int n2 = 0;
		
		memcpy(&n2, &n, sizeof(n2));

		// determine the winner
		if(n2 > score)
		{
			score = n2;
			winner = &mn;
		}
	}

	return winner;
}

// v2.0.0.8 PB-PAYEEDET: deterministic legacy weak-check.
//
// HISTORY.  The original implementation iterated vMasternodes and filtered
// by IsEnabled() -- which depends on wall-clock ping freshness
// (MASTERNODE_EXPIRATION_SECONDS, evaluated at Check() time).  Two nodes
// calling this function for the same payee could get different answers
// depending on which dseep pings had been received recently on each.
// Post-restart, with stale lastTimeSeen on the loaded mncache.dat entries,
// a node would mark MNs EXPIRED that other nodes still saw as ENABLED,
// then the CheckAndRemove sweep would not pick them up until much later.
//
// When the CW12 strict path (CountVotingEligible / IsVotingEligible -- both
// deterministic from chain state) failed to engage because fewer than
// MIN_ENABLED_FOR_CONSENSUS voters were present (the canonical post-reboot
// condition: empty mapVoteQueues), validation fell through this function
// and a node-local IsEnabled() divergence flipped to an InvalidChainFound
// chain split.  Observed on testnet 2026-06-10 23:39:06 UTC: staker
// rebooted ~85 min earlier, vMasternodes loaded from mncache.dat with
// stale timestamps, MNs marked EXPIRED, block 2082's payee no longer
// IsEnabled() on this node while still ENABLED on the rest of the fleet.
//
// FIX.  Use the same IsVotingEligible(nBlockHeight) the CW12 strict path
// uses -- a pure function of committed chain state (collateral
// confirmation depth + VOTER_ELIGIBILITY_DEPTH reorg buffer).  Two nodes
// calling it for the same nBlockHeight get the same answer, by
// construction.  This is the same architectural principle the original
// CW12 work established for the strict path, applied to the weak fallback
// path that was missed in that refactor.  See the comment above
// CMasternodeMan::CountVotingEligible for the full rationale -- it applies
// here verbatim.
//
// Also dropped: the mn.Check() call.  Check() mutates activeState on stale
// ping or spent collateral and has the same time-sensitivity that
// CountVotingEligible deliberately avoids; it has no place in a consensus
// validation read.  Spent-collateral MNs are still removed from
// vMasternodes by the normal CheckAndRemove lifecycle, so skipping Check()
// here does not admit spent collateral into the valid-payee set.
//
// Compatibility: no protocol change, no new state, no new RPC.  Behaviour
// pre-activation is unchanged (mnEnginePool.IsBlockchainSynced() == false
// path returns true, as before).  Post-activation, behaviour at the
// validator/builder call sites is identical when MNs are fresh-pinged
// (IsEnabled and IsVotingEligible agree) -- the divergence only appears
// after restart or sustained isolation, which is exactly where this fix
// matters.
bool CMasternodeMan::IsPayeeAValidMasternode(CScript payee, int nBlockHeight)
{
	if(!mnEnginePool.IsBlockchainSynced())
	{
		return true;
	}

	// Tier 1: live MN list view, chain-derived eligibility.
	// Authoritative when our local view reflects network reality.
	for(CMasternode& mn : vMasternodes)
	{
		if(!mn.IsVotingEligible(nBlockHeight))
		{
			continue;
		}

		CScript currentMasternode = GetScriptForDestination(mn.pubkey.GetID());

		if(payee == currentMasternode)
		{
			return true;
		}
	}

	// Tier 2: chain-derived historical attestation.
	//
	// The local vMasternodes view is eventually-consistent and may not
	// reflect MNs that the chain has already accepted as payees -- either
	// during a resync where dseg gossip has not yet populated our list, or
	// for an MN that has since decommissioned but was paid earlier.  In
	// those cases the chain is used as the attestation: the payee script
	// has appeared as an MN-slot payee in the startup walk (up to
	// MAX_LASTPAID_SCAN_DEPTH blocks) or as a tip payee since startup.
	//
	// v2.0.0.9 rc9 (review 2 1.A5): this is LOOSER than "the current chain
	// accepted it".  Entries have no age limit in practice and are not
	// removed on reorg, so a payee seen as tip payee on a since-orphaned
	// branch also passes.  See the SIZE / PRUNING note in cmasternodeman.h;
	// ageing out is a v2.0.1.0 item (V2).  The stricter checks (CW12
	// voted-consensus, payment amount, devops slot) are unaffected.
	if(IsPayeeHistoricallyAttested(payee))
	{
		return true;
	}

	return false;
}

std::vector<CMasternode> CMasternodeMan::GetFullMasternodeVector()
{
	this->Check();

	return vMasternodes;
}

int CMasternodeMan::GetMasternodeRank(const CTxIn& vin, int64_t nBlockHeight, int minProtocol, bool fOnlyActive)
{
	std::vector<std::pair<unsigned int, CTxIn>> vecMasternodeScores;

	//make sure we know about this block
	uint256 hash = 0;

	if(!GetBlockHash(hash, nBlockHeight))
	{
		return -1;
	}

	// scan for winner
	for(CMasternode& mn : vMasternodes)
	{
		if(mn.protocolVersion < minProtocol)
		{
			continue;
		}
		
		if(fOnlyActive)
		{
			mn.Check();
			
			if(!mn.IsEnabled())
			{
				continue;
			}
		}

		uint256 n = mn.CalculateScore(1, nBlockHeight);
		unsigned int n2 = 0;
		
		memcpy(&n2, &n, sizeof(n2));

		vecMasternodeScores.push_back(std::make_pair(n2, mn.vin));
	}

	sort(vecMasternodeScores.rbegin(), vecMasternodeScores.rend(), CompareValueOnly<CTxIn>());

	int rank = 0;

	for(std::pair<unsigned int, CTxIn>& s : vecMasternodeScores)
	{
		rank++;
		
		if(s.second == vin)
		{
			return rank;
		}
	}

	return -1;
}

std::vector<std::pair<int, CMasternode>> CMasternodeMan::GetMasternodeRanks(int64_t nBlockHeight, int minProtocol)
{
	std::vector<std::pair<unsigned int, CMasternode>> vecMasternodeScores;
	std::vector<std::pair<int, CMasternode>> vecMasternodeRanks;

	//make sure we know about this block
	uint256 hash = 0;
	if(!GetBlockHash(hash, nBlockHeight))
	{
		return vecMasternodeRanks;
	}

	// scan for winner
	for(CMasternode& mn : vMasternodes)
	{
		mn.Check();

		if(mn.protocolVersion < minProtocol)
		{
			continue;
		}
		
		if(!mn.IsEnabled())
		{
			continue;
		}

		uint256 n = mn.CalculateScore(1, nBlockHeight);
		unsigned int n2 = 0;
		
		memcpy(&n2, &n, sizeof(n2));

		vecMasternodeScores.push_back(std::make_pair(n2, mn));
	}

	sort(vecMasternodeScores.rbegin(), vecMasternodeScores.rend(), CompareValueOnly<CMasternode>());

	int rank = 0;
	for(std::pair<unsigned int, CMasternode>& s : vecMasternodeScores)
	{
		rank++;
		
		vecMasternodeRanks.push_back(std::make_pair(rank, s.second));
	}

	return vecMasternodeRanks;
}

CMasternode* CMasternodeMan::GetMasternodeByRank(int nRank, int64_t nBlockHeight, int minProtocol, bool fOnlyActive)
{
	std::vector<std::pair<unsigned int, CTxIn>> vecMasternodeScores;

	// scan for winner
	for(CMasternode& mn : vMasternodes)
	{
		if(mn.protocolVersion < minProtocol)
		{
			continue;
		}
		
		if(fOnlyActive)
		{
			mn.Check();
			
			if(!mn.IsEnabled())
			{
				continue;
			}
		}

		uint256 n = mn.CalculateScore(1, nBlockHeight);
		unsigned int n2 = 0;
		
		memcpy(&n2, &n, sizeof(n2));

		vecMasternodeScores.push_back(std::make_pair(n2, mn.vin));
	}

	sort(vecMasternodeScores.rbegin(), vecMasternodeScores.rend(), CompareValueOnly<CTxIn>());

	int rank = 0;
	for(std::pair<unsigned int, CTxIn>& s : vecMasternodeScores)
	{
		rank++;
		
		if(rank == nRank)
		{
			return Find(s.second);
		}
	}

	return NULL;
}

void CMasternodeMan::ProcessMasternodeConnections()
{
	LOCK(cs_vNodes);

	if(!mnEnginePool.pSubmittedToMasternode)
	{
		return;
	}

	for(CNode* pnode : vNodes)
	{
		if(mnEnginePool.pSubmittedToMasternode->addr == pnode->addr)
		{
			continue;
		}
		
		if(pnode->fMNengineMaster)
		{
			LogPrintf("Closing masternode connection %s \n", pnode->addr.ToString().c_str());
			
			pnode->CloseSocketDisconnect();
		}
	}
}

void CMasternodeMan::ProcessMessage(CNode* pfrom, std::string& strCommand, CDataStream& vRecv)
{
	// this is a snapshot node. will only sync until certain block
	if (maxBlockHeight != -1 && pindexBest->nHeight >= maxBlockHeight)
	{
		return;
	}

	//Normally would disable functionality, NEED this enabled for staking.
	//if(fLiteMode)
	//{
	//	return;
	//}

	// FINDING-2026-011: use the stall-tolerant check here.  The strict
	// IsBlockchainSynced() drops ALL dsee/dseep once the tip is > 1h old,
	// which on a stalled chain permanently prevents vMasternodes from
	// repopulating -- the list needed to resolve the stall.  This variant
	// still refuses gossip during genuine initial sync / import / reindex.
	if(!mnEnginePool.IsMasternodeListSyncable())
	{
		return;
	}

	LOCK(cs_process_message);

	if (strCommand == "dsee") //MNengine Election Entry
	{
		CTxIn vin;
		CService addr;
		CPubKey pubkey;
		CPubKey pubkey2;
		std::vector<unsigned char> vchSig;
		int64_t sigTime;
		int count;
		int current;
		int64_t lastUpdated;
		int protocolVersion;
		CScript donationAddress;
		int donationPercentage;
		std::string strMessage;

		// 70047 and greater
		vRecv >> vin
				>> addr
				>> vchSig
				>> sigTime
				>> pubkey
				>> pubkey2
				>> count
				>> current
				>> lastUpdated
				>> protocolVersion
				>> donationAddress
				>> donationPercentage;

		// make sure signature isn't in the future (past is OK)
		if (sigTime > GetAdjustedTime() + 60 * 60)
		{
			LogPrintf("dsee - Signature rejected, too far into the future %s\n", vin.ToString().c_str());
			
			return;
		}

		// v2.0.0.9 rc12: lastUpdated is not part of the signed message.  Keep
		// it within [sigTime, now] before it is stored (new entry) or relayed.
		lastUpdated = std::min(std::max(lastUpdated, sigTime), GetAdjustedTime());

		bool isLocal = addr.IsRFC1918() || addr.IsLocal();
		//if(RegTest())
		//{
		//	isLocal = false;
		//}
		
		std::string vchPubKey(pubkey.begin(), pubkey.end());
		std::string vchPubKey2(pubkey2.begin(), pubkey2.end());

		strMessage = addr.ToString() +
						boost::lexical_cast<std::string>(sigTime) +
						vchPubKey +
						vchPubKey2 +
						boost::lexical_cast<std::string>(protocolVersion) +
						donationAddress.ToString() +
						boost::lexical_cast<std::string>(donationPercentage);

		if(donationPercentage < 0 || donationPercentage > 100)
		{
			LogPrintf("dsee - donation percentage out of range %d\n", donationPercentage);
			
			return;     
		}
		
		if(protocolVersion < MIN_POOL_PEER_PROTO_VERSION)
		{
			LogPrintf("dsee - ignoring outdated masternode %s protocol version %d\n", vin.ToString().c_str(), protocolVersion);
			
			return;
		}

		CScript pubkeyScript;
		pubkeyScript.SetDestination(pubkey.GetID());

		if(pubkeyScript.size() != 25)
		{
			LogPrintf("dsee - pubkey the wrong size\n");
			
			Misbehaving(pfrom->GetId(), 100);
			
			return;
		}

		CScript pubkeyScript2;
		pubkeyScript2.SetDestination(pubkey2.GetID());

		if(pubkeyScript2.size() != 25)
		{
			LogPrintf("dsee - pubkey2 the wrong size\n");
			
			Misbehaving(pfrom->GetId(), 100);
			
			return;
		}

		if(!vin.scriptSig.empty())
		{
			LogPrintf("dsee - Ignore Not Empty ScriptSig %s\n",vin.ToString().c_str());
			
			return;
		}

		std::string errorMessage = "";
		
		if(!mnEngineSigner.VerifyMessage(pubkey, vchSig, strMessage, errorMessage))
		{
			LogPrintf("dsee - WARNING - Could not verify masternode address signature\n");
			
			Misbehaving(pfrom->GetId(), 100);
			
			return;
		}

		//search existing masternode list, this is where we update existing masternodes with new dsee broadcasts
		CMasternode* pmn = this->Find(vin);
		
		// if we are a masternode but with undefined vin and this dsee is ours (matches our Masternode privkey) then just skip this part
		if(pmn != NULL && !(fMasterNode && activeMasternode.vin == CTxIn() && pubkey2 == activeMasternode.pubKeyMasternode))
		{
			// Detect whether the incoming dsee carries field changes compared
			// to what we have cached.  If yes, we MUST process it -- even if
			// dseep heartbeats have kept lastTimeSeen fresh -- so that
			// protocol/addr/donation changes propagate network-wide.  Prior
			// to this fix the `!UpdatedWithin(5min)` gate silently dropped
			// virtually all live update broadcasts because dseep heartbeats
			// (arriving every minute) kept lastTimeSeen too recent for the
			// gate to ever open.  See UAT-followup.md U2.
			bool fieldsChanged = (pmn->protocolVersion != protocolVersion ||
								  pmn->addr != addr ||
								  pmn->donationAddress != donationAddress ||
								  pmn->donationPercentage != donationPercentage ||
								  pmn->pubkey2 != pubkey2);

			// v2.0.0.9 TODO 2.1 (CW3): conflicting-dsee diagnostic.
			//
			// WHY.  Section 2.2 -- chain-wide equivocation enforcement -- is
			// deferred indefinitely, because block validity must never depend on
			// node-local state (that is the FINDING-2026-009 class).  The
			// consequence of NOT enforcing is that when a conflict does occur the
			// node absorbs it silently: the dsee is either applied or dropped, and
			// nothing in the log says WHICH field disagreed or WHO sent it.
			//
			// That is the gap this closes.  With no enforcement, good diagnostics
			// are the only way an operator distinguishes a misconfigured node
			// broadcasting under another node's vin from an actual spoof attempt.
			// The two look identical from the outside; they differ only in the
			// detail printed here.
			//
			// Diagnostic ONLY.  No behaviour change: `fieldsChanged` and
			// `acceptable` are computed exactly as before and neither is modified.
			//
			// Gated behind -debug=masternode in the accepted case (routine churn --
			// operators change ports and donation splits), but logged
			// UNCONDITIONALLY when a field conflict is REJECTED.  A rejected
			// conflict is the interesting one: it means someone signed a
			// competing dsee for a vin we already track, and it is exactly the
			// signal that would otherwise be invisible.
			if (fieldsChanged)
			{
				std::string strConflicts;

				if (pmn->protocolVersion != protocolVersion)
				{
					strConflicts += strprintf(" protocol(%d->%d)", pmn->protocolVersion, protocolVersion);
				}

				if (pmn->addr != addr)
				{
					strConflicts += strprintf(" addr(%s->%s)", pmn->addr.ToString(), addr.ToString());
				}

				if (pmn->donationAddress != donationAddress)
				{
					strConflicts += strprintf(" donationAddress(%s->%s)",
						pmn->donationAddress.ToString(), donationAddress.ToString());
				}

				if (pmn->donationPercentage != donationPercentage)
				{
					strConflicts += strprintf(" donationPct(%d->%d)",
						pmn->donationPercentage, donationPercentage);
				}

				if (pmn->pubkey2 != pubkey2)
				{
					strConflicts += " pubkey2(CHANGED)";
				}

				// Why the broadcast would be refused, if it is.  Mirrors the
				// `acceptable` terms above -- keep in lockstep if those change.
				std::string strReject;

				if (pmn->pubkey != pubkey)
				{
					// The serious one: a different collateral key claiming this vin.
					strReject += " pubkey-mismatch";
				}

				if (pmn->sigTime >= sigTime)
				{
					strReject += strprintf(" not-newer(cached=%d,incoming=%d)", pmn->sigTime, sigTime);
				}

				if (strReject.empty())
				{
					LogPrint("masternode",
						"CW3 dsee-conflict ACCEPTED vin=%s peer=%s changed:%s\n",
						vin.prevout.ToStringShort(), pfrom->addr.ToString(), strConflicts);
				}
				else
				{
					LogPrintf(
						"CW3 dsee-conflict REJECTED vin=%s peer=%s changed:%s reason:%s\n",
						vin.prevout.ToStringShort(), pfrom->addr.ToString(), strConflicts, strReject);
				}
			}

			// Anti-replay is the primary defense: only accept newer sigTime.
			// Anti-spoof: pubkey must match what we have cached.
			// Anti-flood: rate-limit IDENTICAL dsees (no field change) via
			// the original UpdatedWithin check; bypass that limit when
			// actual change is being reported.
			bool acceptable =
				(pmn->pubkey == pubkey) &&
				(pmn->sigTime < sigTime) &&
				(count == -1 || fieldsChanged) &&
				(!pmn->UpdatedWithin(MASTERNODE_MIN_DSEE_SECONDS) || fieldsChanged);

			if(acceptable)
			{
				pmn->UpdateLastSeen();

				// v2.0.0.8 hotfix Issue 1: wire Path A auto-clear into the
				// dsee known-MN-update path.  Without this call the documented
				// "Cleared by OnFreshDsee (Path A)" contract is dead code in
				// steady state -- the existing call site at line ~1036 only
				// fires in the new-MN-add path.  See
				// v208-Issue1-OnFreshDsee-wiring-SPEC.md.
				voteTracker.OnFreshDsee(vin.prevout);

				// v2.0.0.9 W-12: NO connect probe here any more.
				//
				// This ran CheckNode() -- a BLOCKING outbound connect to the announced
				// address, inside the message handler, once per update received -- and set
				// isPortOpen from the result.  That measured the RECEIVER's connectivity: an
				// IPv4-only node cannot reach an IPv6 address, so it disabled every IPv6
				// masternode that changed address and stopped relaying the change.  See
				// IsEnabled() in cmasternode.cpp for the full reasoning.
				//
				// It was also a stall vector: anyone could announce unreachable addresses
				// and hold the message thread for a connect timeout each.
				//
				// isPortOpen is written true so the persisted field stays sane for any
				// future reader; IsEnabled() no longer consults it.
				pmn->isPortOpen = true;
				
				// Still offer the masternode to addrman as a peer candidate, as before --
				// but gated on IsReachable() (does this node have a route to that address
				// FAMILY at all?), which is non-blocking.  Keeps the original "only add
				// peers we can route to" intent without the per-message connect.
				if (IsReachable(addr))
				{
					addrman.Add(CAddress(addr), pfrom->addr, 2*60*60); // use this as a peer
				}

				LogPrintf("dsee - Got updated entry for %s%s\n",
						  addr.ToString().c_str(),
						  fieldsChanged ? " (fields changed)" : "");

				pmn->pubkey2 = pubkey2;
				pmn->sigTime = sigTime;
				pmn->sig = vchSig;
				pmn->protocolVersion = protocolVersion;
				pmn->addr = addr;

				// v2.0.0.9 W-14: if this update is for OUR OWN masternode, adopt the
				// announced address as our signing service.
				//
				// A cold node takes its service from the first dsee it receives for itself
				// (EnableHotColdMasterNode, new-entry path) and previously NEVER refreshed
				// it: once REMOTELY_ENABLED, later updates for itself take this update path,
				// which changed the list entry but not activeMasternode.service.  After a
				// host move -- or if that first dsee came from a peer still holding the old
				// address -- the node kept signing dseep with the OLD address.  dseep is
				// verified against the RECEIVER's stored addr, so every node holding the
				// correct address rejected every ping ("Could not verify masternode address
				// signature") and the entry expired network-wide while its address was
				// correct everywhere.  Only a restart recovered it.
				//
				// The announcement is authoritative: its collateral-key signature was
				// verified above, and pubkey2 is our operator key.
				//
				// vin is matched as well as pubkey2, DELIBERATELY.  An operator who reuses
				// one masternodeprivkey across several masternodes shares a pubkey2 between
				// them; on pubkey2 alone an update for masternode A would rewrite the
				// service of the daemon running B, and break B's pings instead.
				//
				// Threading: EnableHotColdMasterNode already writes activeMasternode.service
				// from this same handler without a lock; this adds a write under identical
				// conditions, not a new race.
				if (fMasterNode &&
					activeMasternode.status == MASTERNODE_REMOTELY_ENABLED &&
					pubkey2 == activeMasternode.pubKeyMasternode &&
					vin == activeMasternode.vin &&
					(CService)addr != activeMasternode.service)
				{
					LogPrintf("dsee - our own masternode address changed %s -> %s; "
						"signing future pings with the new address\n",
						activeMasternode.service.ToString().c_str(),
						addr.ToString().c_str());
					activeMasternode.service = addr;
				}
				pmn->donationAddress = donationAddress;
				pmn->donationPercentage = donationPercentage;
				pmn->Check();

				// v2.0.0.8 M3 patch 4: if this MN has a stale (paidHeight==0)
				// cache entry, take this opportunity to walk the chain and
				// fix it.  Handles the case where an observer restarts after
				// MNs joined the network -- old mncache.dat lacks payments
				// for those MNs, this dsee path now backfills.  See U3.
				if (mapLastPaidHeight.find(vin.prevout) == mapLastPaidHeight.end())
				{
					RecomputeLastPaidHeight(pmn);
				}

				// Only RELAY when this was a live broadcast (count == -1).
				// Sync-time responses (count != -1) are accepted for local
				// state update but not amplified -- the originating peer is
				// already broadcasting the live version network-wide.
				if(count == -1 && pmn->IsEnabled())
				{
					mnodeman.RelayMasternodeEntry(
						vin, addr, vchSig, sigTime, pubkey, pubkey2, count, current,
						lastUpdated, protocolVersion, donationAddress, donationPercentage
					);
				}
			}

			return;
		}

		// make sure the vout that was signed is related to the transaction that spawned the masternode
		//  - this is expensive, so it's only done once per masternode
		// v2.0.0.9 W-17: penalise only what we can actually check.
		//
		// This was a single boolean: false -> Misbehaving(pfrom, 100), an instant ban.
		// But the boolean is false BOTH when the collateral transaction is missing
		// from OUR chain and when it is present and wrong.  A syncing node cannot read
		// collateral it has not reached, so it banned every peer that answered its
		// list request -- and the gate above let it ask from height 0 on testnet
		// (empty checkpoint map) and ~214,000 blocks early on mainnet.
		//
		// The fleet seed hit exactly this: one reachable peer, banned in the same
		// second, and the sync never started.
		//
		//   not found + we may lack it -> 0    normal while syncing; drop it quietly
		//   not found + caught up      -> 20   a vin that does not exist is suspicious,
		//                                      but a reorg or a race can also cause it;
		//                                      five of them still reach the ban score
		//   found + mismatched         -> 100  the peer is demonstrably wrong
		//
		// v2.0.0.9 rc8 (B4): "we may lack it" is now judged against the collateral
		// confirmation margin, not IsBehindPeers()' 144-block slack.  A collateral
		// needs only MASTERNODE_MIN_CONFIRMATIONS (7) confirmations on the sender's
		// chain, so a node more than 7 blocks behind can legitimately be missing it --
		// but IsBehindPeers() called a node up to 144 blocks behind "caught up" and
		// charged the peer 20.  The peer-height estimate is also fixed at connect
		// time and under-reports on long-lived connections, so a tip older than the
		// same margin at target spacing (7 x 120 s) counts as "may lack it" too.
		CMNengineSigner::VinPubkeyResult vinCheck =
			mnEngineSigner.CheckVinPubkeyAssociation(vin, pubkey);
		
		if(vinCheck == CMNengineSigner::VINPUBKEY_MISMATCH)
		{
			LogPrintf("dsee - Got mismatched pubkey and vin\n");
		
			Misbehaving(pfrom->GetId(), 100);
		
			return;
		}
		
		if(vinCheck == CMNengineSigner::VINPUBKEY_TX_NOT_FOUND)
		{
			const CBlockIndex* pindexTip = pindexBest;
			const bool fMayLackCollateral =
				mnEnginePool.IsBehindPeersBy(MASTERNODE_MIN_CONFIRMATIONS) ||
				pindexTip == NULL ||
				(GetAdjustedTime() - pindexTip->GetBlockTime()) >
					(int64_t)MASTERNODE_MIN_CONFIRMATIONS * GetTargetSpacing;

			if(fMayLackCollateral)
			{
				LogPrintf("dsee - collateral tx %s not in our chain yet and we may be "
						  "behind; ignoring this entry without penalty\n",
						  vin.prevout.hash.ToString().substr(0,10).c_str());
			}
			else
			{
				LogPrintf("dsee - collateral tx %s not found while we appear synced; "
						  "applying a reduced penalty\n",
						  vin.prevout.hash.ToString().substr(0,10).c_str());
		
				Misbehaving(pfrom->GetId(), 20);
			}
		
			return;
		}

		LogPrint("masternode", "dsee - Got NEW masternode entry %s\n", addr.ToString().c_str());

		// make sure it's still unspent
		//  - this is checked later by .check() in many places and by ThreadCheckMNenginePool()

		CValidationState state;
		CTransaction tx = CTransaction();
		CTxOut vout = CTxOut(MNengine_POOL_MAX, mnEnginePool.collateralPubKey);
		tx.vin.push_back(vin);
		tx.vout.push_back(vout);
		bool fAcceptable = false;
		
		{
			TRY_LOCK(cs_main, lockMain);
			
			if(!lockMain)
			{
				return;
			}
			
			fAcceptable = AcceptableInputs(mempool, tx, false, NULL);
		}
		
		if(fAcceptable)
		{
			LogPrint("masternode", "dsee - Accepted masternode entry %i %i\n", count, current);

			if(GetInputAge(vin) < MASTERNODE_MIN_CONFIRMATIONS)
			{
				LogPrintf("dsee - Input must have least %d confirmations\n", MASTERNODE_MIN_CONFIRMATIONS);
				
				// v2.0.0.8 Round 4-A: GetInputAge returns the collateral
				// confirmation depth RELATIVE TO THIS NODE'S OWN CHAIN
				// HEIGHT.  A node that is still syncing / behind sees a
				// lower age than a fully-synced node, so a perfectly
				// valid dsee for a real masternode can fail this check
				// purely because the receiver has not caught up.  Only
				// score misbehaviour when NOT in initial block download
				// -- i.e. when a too-young collateral is a real protocol
				// fault rather than a local sync-gap artifact.  The dsee
				// is rejected (return) either way.
				if (!IsInitialBlockDownload())
				{
					Misbehaving(pfrom->GetId(), 20);
				}
				
				return;
			}

			// verify that sig time is legit in past
			// should be at least not earlier than block when 2,000,000 DigitalNote tx got MASTERNODE_MIN_CONFIRMATIONS
			uint256 hashBlock = 0;
			GetTransaction(vin.prevout.hash, tx, hashBlock);
			std::map<uint256, CBlockIndex*>::iterator mi = mapBlockIndex.find(hashBlock);
			
			if (mi != mapBlockIndex.end() && (*mi).second)
			{
				CBlockIndex* pMNIndex = (*mi).second; // block for 2,000,000 DigitalNote tx -> 1 confirmation
				CBlockIndex* pConfIndex = FindBlockByHeight((pMNIndex->nHeight + MASTERNODE_MIN_CONFIRMATIONS - 1)); // block where tx got MASTERNODE_MIN_CONFIRMATIONS
				
				if(pConfIndex->GetBlockTime() > sigTime)
				{
					LogPrintf(
						"dsee - Bad sigTime %d for masternode %20s %105s (%i conf block is at %d)\n",
						sigTime,
						addr.ToString(),
						vin.ToString(),
						MASTERNODE_MIN_CONFIRMATIONS,
						pConfIndex->GetBlockTime()
					);
					
					return;
				}
			}
			
			// use this as a peer
			addrman.Add(CAddress(addr), pfrom->addr, 2*60*60);

			//doesn't support multisig addresses
			if(donationAddress.IsPayToScriptHash())
			{
				donationAddress = CScript();
				donationPercentage = 0;
			}

			// add our masternode
			CMasternode mn(addr, vin, pubkey, vchSig, sigTime, pubkey2, protocolVersion, donationAddress, donationPercentage);
			mn.UpdateLastSeen(lastUpdated);
			this->Add(mn);

			// v2.0.0.8 M3: Path A equivocation recovery.  A fresh dsee from
			// this voter clears their equivocator status (if under the
			// MAX_EQUIVOCATIONS_PER_SESSION cap).  Path B is the
			// clearequivocator RPC.
			voteTracker.OnFreshDsee(vin.prevout);

			// if it matches our masternodeprivkey, then we've been remotely activated
			// v2.0.0.9: a HOT masternode must not be converted to cold here either.
			//
			// EnableHotColdMasterNode() overwrites status, vin and service.  A hot node
			// has already found its own collateral locally; adopting a dsee for itself
			// would rebind it to remote-enabled mode for no benefit.  Pre-existing gap,
			// guarded now so both the new-entry and update paths agree.
			if(activeMasternode.status != MASTERNODE_IS_CAPABLE &&
				pubkey2 == activeMasternode.pubKeyMasternode && protocolVersion >= MIN_PEER_PROTO_VERSION)
			{
				// v2.0.0.9 FINDING-2026-013: this is the ONE place in the codebase
				// where BOTH versions are known at once -- `protocolVersion` arrived
				// over the wire from the CONTROLLER that started us, and
				// PROTOCOL_VERSION is our own compile-time constant.
				//
				// Historically this comparison was strict and STOPPED the masternode
				// on any mismatch; v2.0.0.7 relaxed it to >= MIN_PEER_PROTO_VERSION
				// because lockstep controller/daemon upgrades are not workable.  That
				// was the right call, but it also meant the daemon stopped SAYING
				// anything about a mismatch it can plainly see.
				//
				// Warn, do not act.  The operator learns that the version other nodes
				// advertise for them is not the version they are running.
				if(protocolVersion != PROTOCOL_VERSION)
				{
					LogPrintf("dsee - NOTE: this masternode was started by a wallet running protocol %d, "
						"but this daemon is %d.  The network will advertise %d for us until we are "
						"restarted from a matching wallet.  See 'mnver' attestations for the real "
						"fleet versions.\n",
						protocolVersion, PROTOCOL_VERSION, protocolVersion);
				}

				activeMasternode.EnableHotColdMasterNode(vin, addr);
			}

			if(count == -1 && !isLocal)
			{
				mnodeman.RelayMasternodeEntry(
					vin, addr, vchSig, sigTime, pubkey, pubkey2, count, current,
					lastUpdated, protocolVersion, donationAddress, donationPercentage
				);
			}
		}
		else
		{
			LogPrintf("dsee - Rejected masternode entry %s\n", addr.ToString().c_str());

			int nDoS = 0;
			
			if (state.IsInvalid(nDoS))
			{
				LogPrintf(
					"dsee - %s from %s %s was not accepted into the memory pool\n",
					tx.GetHash().ToString().c_str(),
					pfrom->addr.ToString().c_str(),
					pfrom->cleanSubVer.c_str()
				);
				
				if (nDoS > 0)
				{
					Misbehaving(pfrom->GetId(), nDoS);
				}
			}
		}
	}
	else if (strCommand == "dseep") //MNengine Election Entry Ping
	{
		CTxIn vin;
		std::vector<unsigned char> vchSig;
		int64_t sigTime;
		bool stop;
		
		vRecv >> vin >> vchSig >> sigTime >> stop;

		//LogPrintf("dseep - Received: vin: %s sigTime: %lld stop: %s\n", vin.ToString().c_str(), sigTime, stop ? "true" : "false");

		if (sigTime > GetAdjustedTime() + 60 * 60)
		{
			// v2.0.0.9 FINDING-2026-002 (TODO 3.12a): demote to -debug=masternode.
			// A misbehaving peer re-broadcasting cached dseeps was observed
			// flooding debug.log at ~26 lines/s via these window rejections.
			LogPrint("masternode", "dseep - Signature rejected, too far into the future %s\n", vin.ToString().c_str());
			
			return;
		}

		if (sigTime <= GetAdjustedTime() - 60 * 60)
		{
			// v2.0.0.9 FINDING-2026-002 (TODO 3.12a): demote to -debug=masternode
			// (this is the exact line that flooded debug.log during the incident).
			LogPrint("masternode", "dseep - Signature rejected, too far into the past %s - %d %d \n", vin.ToString().c_str(), sigTime, GetAdjustedTime());

			// v2.0.0.9 FINDING-2026-002 (TODO 3.12c): a dseep older than the 1h
			// accept window is stale or replayed.  Score the source lightly (+1):
			// ~100 stale dseeps to reach the ban threshold -- above the noise
			// floor for a peer that briefly forwards one stale ping, but enough
			// to auto-disconnect a persistent flooder.  Kept at +1 deliberately;
			// higher values risk false positives on clock skew / suspend-resume.
			Misbehaving(pfrom->GetId(), 1);

			return;
		}

		// v2.0.0.9 FINDING-2026-002 (TODO 3.12b): dedup before any expensive work
		// (Find + signature verify).  A peer replaying identical cached dseeps
		// within the 1h accept window would otherwise be fully processed every
		// time (~78x traffic/CPU amplification observed).  Serialized by
		// cs_process_message; mirrors mapSeenMasternodeVotes in cmasternodepayments.
		{
			CDataStream ssDseep(SER_GETHASH, 0);
			ssDseep << vin << sigTime << stop << vchSig;
			uint256 hashDseep = Hash(ssDseep.begin(), ssDseep.end());

			int64_t nNow = GetTime();

			// Opportunistic GC (at most once per 60s): drop entries older than the
			// accept window, then clear entirely if still over the memory backstop.
			if (nNow - nLastDseepCleanup > 60)
			{
				nLastDseepCleanup = nNow;

				std::map<uint256, int64_t>::iterator it = mapSeenDseep.begin();

				while (it != mapSeenDseep.end())
				{
					if (it->second < nNow - MASTERNODE_DSEEP_SEEN_RETENTION)
					{
						mapSeenDseep.erase(it++);
					}
					else
					{
						++it;
					}
				}

				if (mapSeenDseep.size() > MASTERNODE_DSEEP_SEEN_MAX)
				{
					LogPrint("masternode", "dseep - mapSeenDseep exceeded %d entries, clearing\n", (int)MASTERNODE_DSEEP_SEEN_MAX);

					mapSeenDseep.clear();
				}
			}

			if (mapSeenDseep.count(hashDseep))
			{
				// Already handled this exact dseep; drop silently (no relay, no
				// re-verify, no re-log).
				return;
			}

			mapSeenDseep[hashDseep] = nNow;
		}

		// see if we have this masternode
		CMasternode* pmn = this->Find(vin);
		
		if(pmn != NULL && pmn->protocolVersion >= MIN_POOL_PEER_PROTO_VERSION)
		{
			// LogPrintf("dseep - Found corresponding mn for vin: %s\n", vin.ToString().c_str());
			// take this only if it's newer
			if(pmn->lastDseep < sigTime)
			{
				std::string strMessage = pmn->addr.ToString() + boost::lexical_cast<std::string>(sigTime) + boost::lexical_cast<std::string>(stop);
				std::string errorMessage = "";
				
				if(!mnEngineSigner.VerifyMessage(pmn->pubkey2, vchSig, strMessage, errorMessage))
				{
					LogPrintf("dseep - WARNING - Could not verify masternode address signature %s \n", vin.ToString().c_str());
					
					//Misbehaving(pfrom->GetId(), 100);
					
					return;
				}

				pmn->lastDseep = sigTime;

				// v2.0.0.9 rc9 note (review 2 2.#28, inherited): this gate is the
				// ONLY place a dseep refreshes lastTimeSeen, and it passes at most
				// once per MASTERNODE_MIN_DSEEP_SECONDS (30 min) per masternode.
				// So a "stop" that arrives within 30 min of the last refresh is
				// ignored here, and other nodes keep listing the masternode until
				// it expires (MASTERNODE_EXPIRATION_SECONDS, ~65 min).  Behaviour
				// change is on the v2.0.1.0 list.
				if(!pmn->UpdatedWithin(MASTERNODE_MIN_DSEEP_SECONDS))
				{
					if(stop)
					{
						pmn->Disable();
					}
					else
					{
						pmn->UpdateLastSeen();

						// v2.0.0.8 hotfix Issue 1: wire Path A auto-clear into
						// the dseep heartbeat handler.  dseep refreshes an entry
						// at most once per MASTERNODE_MIN_DSEEP_SECONDS (30 min,
						// see the gate above).  v2.0.0.9 rc9 note: equivocator
						// state is never set any more (hotfix Issue 3), so this
						// call is a no-op; removal is v2.0.1.0.
						// See v208-Issue1-OnFreshDsee-wiring-SPEC.md.
						voteTracker.OnFreshDsee(vin.prevout);

						pmn->Check();
						
						if(!pmn->IsEnabled())
						{
							return;
						}
					}
					
					mnodeman.RelayMasternodeEntryPing(vin, vchSig, sigTime, stop);
				}
			}
			
			return;
		}

		LogPrint("masternode", "dseep - Couldn't find masternode entry %s\n", vin.ToString().c_str());

		std::map<COutPoint, int64_t>::iterator i = mWeAskedForMasternodeListEntry.find(vin.prevout);
		
		if (i != mWeAskedForMasternodeListEntry.end())
		{
			int64_t t = (*i).second;
			
			if (GetTime() < t)
			{
				return; // we've asked recently
			}
		}

		// ask for the dsee info once from the node that sent dseep

		LogPrintf("dseep - Asking source node for missing entry %s\n", vin.ToString().c_str());
		
		pfrom->PushMessage("dseg", vin);
		
		int64_t askAgain = GetTime()+ MASTERNODE_MIN_DSEEP_SECONDS;
		
		mWeAskedForMasternodeListEntry[vin.prevout] = askAgain;
	}
	else if (strCommand == "mvote") //Masternode Vote
	{
		CTxIn vin;
		std::vector<unsigned char> vchSig;
		int nVote;
		
		vRecv >> vin >> vchSig >> nVote;

		// see if we have this Masternode
		CMasternode* pmn = this->Find(vin);
		
		if(pmn != NULL)
		{
			if((GetAdjustedTime() - pmn->lastVote) > (60*60))
			{
				std::string strMessage = vin.ToString() + boost::lexical_cast<std::string>(nVote);
				std::string errorMessage = "";
				
				if(!mnEngineSigner.VerifyMessage(pmn->pubkey2, vchSig, strMessage, errorMessage))
				{
					LogPrintf("mvote - WARNING - Could not verify masternode address signature %s \n", vin.ToString().c_str());
					
					return;
				}

				pmn->nVote = nVote;
				pmn->lastVote = GetAdjustedTime();

				//send to all peers
				LOCK(cs_vNodes);
				
				for(CNode* pnode : vNodes)
				{
					pnode->PushMessage("mvote", vin, vchSig, nVote);
				}
			}

			return;
		}
	}
	else if (strCommand == "mnver") //v2.0.0.9: masternode self-attested protocol version
	{
		// FINDING-2026-013.  A masternode reports ITS OWN protocol version,
		// signed with masternodeprivkey.
		//
		// WHY THIS MESSAGE EXISTS.  mn.protocolVersion is stamped by whichever
		// wallet last ran 'masternode start' -- the collateral holder -- using
		// THAT wallet's PROTOCOL_VERSION.  It describes the CONTROLLER, not the
		// daemon at this address, and never refreshes unless the operator
		// re-runs start.  Fleet-version telemetry built on it is therefore
		// unsound, and it fails in the REASSURING direction: entries read
		// "upgraded" when only controllers were restarted.
		//
		// >>> ADVISORY ONLY.  nAttestedVersion is NOT read by consensus. <<<
		// Since v2.0.0.9 (TODO 3.39) CountVotingEligible() reads no version at
		// all.  Promoting this into consensus would put gossip back into the
		// denominator (FINDING-2026-014).  DO NOT quietly promote it.
		CTxIn vin;
		int nVersion = 0;
		int64_t sigTime = 0;
		std::vector<unsigned char> vchSig;

		vRecv >> vin >> nVersion >> sigTime >> vchSig;

		// Same clock-skew window dseep uses: reject anything implausibly far
		// ahead of or behind our adjusted time.
		if (sigTime > GetAdjustedTime() + 60 * 60)
		{
			LogPrint("masternode", "mnver - Signature rejected, too far into the future %s\n",
				vin.ToString());

			return;
		}

		if (sigTime <= GetAdjustedTime() - 60 * 60)
		{
			LogPrint("masternode", "mnver - Signature rejected, too far into the past %s\n",
				vin.ToString());

			return;
		}

		CMasternode* pmn = this->Find(vin);

		if (pmn == NULL)
		{
			// Unknown masternode.  Deliberately NOT asking for it here: an
			// unauthenticated stranger must not be able to make us fan out
			// dseg requests.  It will arrive via the normal dsee path.
			return;
		}

		// Anti-replay: only ever move forward.  Also makes a flood of repeated
		// attestations cheap to drop.
		if (sigTime <= pmn->nAttestedTime)
		{
			return;
		}

		// Sanity-bound the claim before doing signature work.
		if (nVersion < MIN_PEER_PROTO_VERSION || nVersion > 99999999)
		{
			LogPrint("masternode", "mnver - implausible version %d from %s\n",
				nVersion, vin.ToString());

			return;
		}

		// Bound to the vin so an attestation cannot be replayed against a
		// different masternode.  Verified against pubkey2 -- the masternode's
		// own key -- exactly as dseep does.
		std::string strMessage = vin.ToString() +
								 boost::lexical_cast<std::string>(nVersion) +
								 boost::lexical_cast<std::string>(sigTime);

		std::string errorMessage = "";

		if (!mnEngineSigner.VerifyMessage(pmn->pubkey2, vchSig, strMessage, errorMessage))
		{
			LogPrintf("mnver - WARNING - could not verify version attestation for %s: %s\n",
				vin.ToString(), errorMessage);

			return;
		}

		bool fChanged = (pmn->nAttestedVersion != nVersion);

		pmn->nAttestedVersion = nVersion;
		pmn->nAttestedTime = sigTime;

		// Log only on CHANGE.  This arrives once a minute per masternode; an
		// unconditional line here would be the TODO 3.36 defect all over again.
		if (fChanged)
		{
			LogPrintf("mnver - %s attests protocol %d (dsee-advertised: %d)%s\n",
				vin.ToString(), nVersion, pmn->protocolVersion,
				(nVersion != pmn->protocolVersion) ? "  <-- MISMATCH" : "");
		}

		// Relay onward so the attestation reaches the whole network, the same
		// way dseep propagates.
		mnodeman.RelayMasternodeVersion(vin, nVersion, sigTime, vchSig);
	}

	else if (strCommand == "dsegk") //Get the entries for one operator key
	{
		// v2.0.0.9 W-15 option B: targeted self-lookup by operator key.
		//
		// WHY.  A cold masternode reaches status 9 only by RECEIVING its own dsee;
		// loading mncache.dat does not do it.  After a restart its only route was the
		// FULL-list dseg, which is rate limited per IP for 3 hours -- so on a host
		// running several cold masternodes the first to restart consumed the
		// allowance and the rest sat at status 2 until an operator ran start-alias.
		//
		// This asks for one specific operator key instead.  The reply is a single
		// entry, so it can be answered far more freely than the whole roster.
		//
		// BACKWARD COMPATIBLE: older nodes ignore unknown commands (main.cpp), the
		// same mechanism mnver already proved in the field.  A requester simply gets
		// no answer from them and falls back to existing behaviour.
		//
		// SCOPE, so nobody expects more of it: this only helps while the entry still
		// EXISTS on peers.  After MASTERNODE_REMOVAL_SECONDS without pings
		// CheckAndRemove erases it network-wide and no lookup can bring it back --
		// start-alias from the collateral wallet remains the only route after a long
		// outage.  Its value is the SHORT restart: a reboot, an upgrade, a crash.
		CPubKey pubkeyWanted;
	
		vRecv >> pubkeyWanted;
	
		if(!pubkeyWanted.IsValid())
		{
			LogPrintf("dsegk - invalid pubkey from %s\n", pfrom->addr.ToString().c_str());
	
			Misbehaving(pfrom->GetId(), 20);
	
			return;
		}
	
		// Rate limit: one answer per (peer IP, key) per window, and a cap on how many
		// DISTINCT keys one IP may probe -- otherwise enumerating random keys would be
		// a free roster scan.
		{
			LOCK(cs);
	
			int64_t nNow = GetTime();
			CKeyID keyWanted = pubkeyWanted.GetID();
			std::pair<CNetAddr, CKeyID> askKey((CNetAddr)pfrom->addr, keyWanted);
	
			// drop expired entries, and count what this IP still has live
			int nLiveForPeer = 0;
			std::map<std::pair<CNetAddr, CKeyID>, int64_t>::iterator it =
				mAskedUsForMasternodeKey.begin();
	
			while(it != mAskedUsForMasternodeKey.end())
			{
				if(it->second < nNow)
				{
					mAskedUsForMasternodeKey.erase(it++);
	
					continue;
				}
	
				if(it->first.first == (CNetAddr)pfrom->addr)
				{
					nLiveForPeer++;
				}
	
				++it;
			}
	
			if(mAskedUsForMasternodeKey.count(askKey) > 0)
			{
				LogPrintf("dsegk - %s already asked for this key recently\n",
						  pfrom->addr.ToString().c_str());
	
				return;
			}
	
			if(nLiveForPeer >= DSEGK_MAX_KEYS_PER_PEER)
			{
				LogPrintf("dsegk - %s has probed %d keys this window; ignoring\n",
						  pfrom->addr.ToString().c_str(), nLiveForPeer);
	
				return;
			}
	
			mAskedUsForMasternodeKey[askKey] = nNow + DSEGK_ASK_AGAIN_SECONDS;
		}
	
		int count = this->size();
		int i = 0;
		int nSent = 0;
	
		{
			LOCK(cs);
	
			for(CMasternode& mn : vMasternodes)
			{
				if(mn.pubkey2 != pubkeyWanted)
				{
					i++;
	
					continue;
				}
	
				pfrom->PushMessage("dsee", mn.vin, mn.addr, mn.sig, mn.sigTime, mn.pubkey, mn.pubkey2, count, i, mn.lastTimeSeen, mn.protocolVersion, mn.donationAddress, mn.donationPercentage);
	
				i++;
				nSent++;
	
				if(nSent >= DSEGK_MAX_REPLIES)
				{
					break;
				}
			}
		}
	
		LogPrintf("dsegk - Sent %d masternode entries to %s\n", nSent,
				  pfrom->addr.ToString().c_str());
	}
	
	else if (strCommand == "dseg") //Get masternode list or specific entry
	{
		CTxIn vin;
		vRecv >> vin;

		if(vin == CTxIn()) //only should ask for this once
		{
			//local network
			if(!pfrom->addr.IsRFC1918() && Params().NetworkID() == CChainParams_Network::MAIN)
			{
				std::map<CNetAddr, int64_t>::iterator i = mAskedUsForMasternodeList.find(pfrom->addr);
				
				if (i != mAskedUsForMasternodeList.end())
				{
					int64_t t = (*i).second;
					
					if (GetTime() < t)
					{
						// v2.0.0.8: a peer re-asking for the masternode
						// list inside the rate-limit window is rate-limited
						// and ignored -- it is NOT scored as misbehaviour.
						// The original code applied Misbehaving(pfrom, 34),
						// a third of a ban, for a re-ask.  A peer that
						// restarts, reconnects, or legitimately re-syncs
						// after a dropped connection has every reason to
						// ask again; punishing that toward a ban is wrong
						// and harms list propagation.  Just drop the
						// duplicate request.
						LogPrintf("dseg - peer %s asked for the list again too soon; ignoring\n",
								  pfrom->addr.ToString());
						
						return;
					}
				}

				int64_t askAgain = GetTime() + MASTERNODES_DSEG_SECONDS;
				mAskedUsForMasternodeList[pfrom->addr] = askAgain;
			}
		} //else, asking for a specific node which is ok

		int count = this->size();
		int i = 0;

		for(CMasternode& mn : vMasternodes)
		{
			if(mn.addr.IsRFC1918())
			{
				continue; //local network
			}
			
			if(mn.IsEnabled())
			{
				LogPrint("masternode", "dseg - Sending masternode entry - %s \n", mn.addr.ToString().c_str());
				
				if(vin == CTxIn())
				{
					pfrom->PushMessage("dsee", mn.vin, mn.addr, mn.sig, mn.sigTime, mn.pubkey, mn.pubkey2, count, i, mn.lastTimeSeen, mn.protocolVersion, mn.donationAddress, mn.donationPercentage);
				}
				else if (vin == mn.vin)
				{
					pfrom->PushMessage("dsee", mn.vin, mn.addr, mn.sig, mn.sigTime, mn.pubkey, mn.pubkey2, count, i, mn.lastTimeSeen, mn.protocolVersion, mn.donationAddress, mn.donationPercentage);
					
					LogPrintf("dseg - Sent 1 masternode entries to %s\n", pfrom->addr.ToString().c_str());
					
					return;
				}
				
				i++;
			}
		}

		LogPrintf("dseg - Sent %d masternode entries to %s\n", i, pfrom->addr.ToString().c_str());
	}
}

void CMasternodeMan::RelayMasternodeEntry(const CTxIn vin, const CService addr, const std::vector<unsigned char> vchSig, const int64_t nNow, const CPubKey pubkey, const CPubKey pubkey2, const int count, const int current, const int64_t lastUpdated, const int protocolVersion, CScript donationAddress, int donationPercentage)
{
	LOCK(cs_vNodes);

	for(CNode* pnode : vNodes)
	{
		pnode->PushMessage(
			"dsee", vin, addr, vchSig, nNow, pubkey, pubkey2, count, current,
			lastUpdated, protocolVersion, donationAddress, donationPercentage
		);
	}
}

void CMasternodeMan::RelayMasternodeEntryPing(const CTxIn vin, const std::vector<unsigned char> vchSig, const int64_t nNow, const bool stop)
{
	LOCK(cs_vNodes);

	for(CNode* pnode : vNodes)
	{
		pnode->PushMessage("dseep", vin, vchSig, nNow, stop);
	}
}

// v2.0.0.9 FINDING-2026-013: relay a self-attested masternode version.
//
// Mirrors RelayMasternodeEntryPing above.  Older nodes ignore the unknown
// "mnver" command (main.cpp:3904, "Ignore unknown commands for extensibility"),
// so this is safe to broadcast unconditionally -- no protocol gate, no
// activation, no compatibility break.
void CMasternodeMan::RelayMasternodeVersion(const CTxIn vin, const int nVersion, const int64_t nNow,
	const std::vector<unsigned char> vchSig)
{
	LOCK(cs_vNodes);

	for(CNode* pnode : vNodes)
	{
		pnode->PushMessage("mnver", vin, nVersion, nNow, vchSig);
	}
}

void CMasternodeMan::Remove(CTxIn vin)
{
	LOCK(cs);

	for(std::vector<CMasternode>::iterator it = vMasternodes.begin(); it != vMasternodes.end(); it++)
	{
		if((*it).vin == vin)
		{
			LogPrint("masternode", "CMasternodeMan: Removing Masternode %s - %i now\n", (*it).addr.ToString().c_str(), size() - 1);

			vMasternodes.erase(it);

			break;
		}
	}
}

std::string CMasternodeMan::ToString() const
{
	std::ostringstream info;

	info << "masternodes: " << (int)vMasternodes.size() <<
			", peers who asked us for masternode list: " << (int)mAskedUsForMasternodeList.size() <<
			", peers we asked for masternode list: " << (int)mWeAskedForMasternodeList.size() <<
			", entries in Masternode list we asked for: " << (int)mWeAskedForMasternodeListEntry.size() <<
			", nDsqCount: " << (int)nDsqCount;

	return info.str();
}

/*
	Return the number of (unique) masternodes
*/    
int CMasternodeMan::size()
{
	return vMasternodes.size();
}

// ===========================================================================
// v2.0.0.8 M1: chain-derived last-paid-height cache
// ===========================================================================

// v2.0.0.9 rc9 (A6): FindByPayeeAddress() was removed.  Its only callers were
// the last-paid hooks, which matched ANY output against it and updated only the
// FIRST masternode with that address (reviews 3.1/3.2).  They now read the
// masternode-slot output (GetMasternodeSlotPayee, below) and update every
// masternode whose payee script matches.

int CMasternodeMan::GetLastPaidHeight(const COutPoint& vinPrevout) const
{
	LOCK(cs);

	std::map<COutPoint, int>::const_iterator it = mapLastPaidHeight.find(vinPrevout);

	if (it == mapLastPaidHeight.end())
	{
		return 0;
	}

	return it->second;
}

// v2.0.0.8 PB-PAYEEDET Tier 2: query historical attestation map.
//
// Returns true if this payee script was recorded as an MN-payment-slot
// payee by the startup walk (up to MAX_LASTPAID_SCAN_DEPTH blocks back) or
// as a tip payee at any time since startup.  v2.0.0.9 rc9 (review 2 1.A5):
// there is no block-height window -- entries never age out in practice and
// are not removed on reorg (see the SIZE / PRUNING note in the header).
//
// Distinct from Tier 1 (live vMasternodes membership): Tier 2 admits
// MNs that have decommissioned but were active in the recent past, and
// admits MNs whose dseg broadcast hasn't reached us yet but whose
// payments are already in chain history.  Both classes legitimately
// pass the "is this a real MN" sniff test.
bool CMasternodeMan::IsPayeeHistoricallyAttested(const CScript& payee) const
{
	LOCK(cs);

	std::map<CScript, int>::const_iterator it = mapHistoricalPayees.find(payee);

	if (it == mapHistoricalPayees.end())
	{
		return false;
	}

	// Log every hit -- this is the empirical signal that Tier 2 caught what
	// Tier 1 missed.  At ~30 MNs on testnet this fires only during initial
	// sync convergence (live mn list incomplete), after which Tier 1 handles
	// everything.
	LogPrintf("CMasternodeMan::IsPayeeHistoricallyAttested -- payee attested by chain history "
			  "at height %d (live mn list incomplete)\n",
			  it->second);

	return true;
}

// v2.0.0.8 PB-PAYEEDET Tier 2: record a chain-tip payee in the
// historical attestation map.  Called by CBlock::SetBestChain when a
// new block becomes the canonical tip.  Idempotent (later calls for the
// same payee update the height to the more recent value).
//
// PRUNING.  Bounded by MAX_LASTPAID_SCAN_DEPTH (50000) DISTINCT SCRIPTS.
// When the map grows past that bound, the lowest-height entries are
// evicted.  v2.0.0.9 rc9 (review 2 1.A5): this is a count of scripts, not
// a block window -- with ~30 payees the bound is never reached, so entries
// never age out.  Ageing out is a v2.0.1.0 item (V2).
void CMasternodeMan::OnBlockAccepted(int nHeight, const CScript& mnPayee)
{
	if (mnPayee.empty())
	{
		return;
	}

	LOCK(cs);

	bool fNewEntry = false;

	// Insert or update; std::max guards against out-of-order calls
	// (e.g. a brief reorg followed by re-advance).
	std::map<CScript, int>::iterator it = mapHistoricalPayees.find(mnPayee);

	if (it == mapHistoricalPayees.end())
	{
		mapHistoricalPayees[mnPayee] = nHeight;
		fNewEntry = true;
	}
	else if (nHeight > it->second)
	{
		it->second = nHeight;
	}

	// Throttled growth log: every 100 heights, log when a new unique payee
	// lands in the map.  Verbose enough to confirm the incremental update
	// path is operating, sparse enough not to spam during fast catchup.
	if (fNewEntry && (nHeight % 100) == 0)
	{
		LogPrintf("CMasternodeMan::OnBlockAccepted -- mapHistoricalPayees now %u entries "
				  "(new payee added at height %d)\n",
				  (unsigned)mapHistoricalPayees.size(), nHeight);
	}

	// Prune oldest entries when over bound.  In practice the bound is
	// rarely reached (active MN set is ~30, so the map contains ~30
	// entries in steady state).  This guard exists for pathological
	// chain histories.
	if (mapHistoricalPayees.size() > (size_t)MAX_LASTPAID_SCAN_DEPTH)
	{
		// Find the height threshold below which entries are evicted:
		// the lowest height that keeps us under the bound.
		std::vector<int> heights;
		heights.reserve(mapHistoricalPayees.size());

		for (std::map<CScript, int>::const_iterator hi = mapHistoricalPayees.begin();
			 hi != mapHistoricalPayees.end(); ++hi)
		{
			heights.push_back(hi->second);
		}

		std::nth_element(heights.begin(),
						 heights.begin() + (heights.size() - MAX_LASTPAID_SCAN_DEPTH),
						 heights.end());
		int evictBelow = heights[heights.size() - MAX_LASTPAID_SCAN_DEPTH];

		for (std::map<CScript, int>::iterator hi = mapHistoricalPayees.begin();
			 hi != mapHistoricalPayees.end(); )
		{
			if (hi->second < evictBelow)
			{
				mapHistoricalPayees.erase(hi++);
			}
			else
			{
				++hi;
			}
		}
	}
}

// v2.0.0.8 PB-MN-FETCH Lite: fire-and-forget dseg request when CheckBlock
// encounters a payee that's not in our local view.  The current block is
// still rejected; this request populates our list so the NEXT relay of
// the same block (or any subsequent block paying the same MN) validates
// cleanly.
//
// Fire-and-forget by necessity: cs_main is held during CheckBlock; a
// synchronous wait would deadlock against inbound mnb processing.
//
// Rate limit: 30s per (peer, payee) prevents amplification under MN
// churn or hostile peer spam.
bool CMasternodeMan::RequestMissingPayeeFromPeer(CNode* pnode, const CScript& payee)
{
	static const int64_t MN_PAYEE_FETCH_COOLDOWN_SECONDS = 30;

	if (!pnode)
	{
		return false;
	}

	CTxDestination dest;

	if (!ExtractDestination(payee, dest))
	{
		return false;
	}

	CKeyID keyId;

	if (!CBitcoinAddress(dest).GetKeyID(keyId))
	{
		return false;
	}

	// Rate limit map: (peer NodeId, payee key-hash) -> earliest-next-ask
	// time.  Static lifetime is fine -- this is purely a network-pacing
	// decision, not consensus state.  Map grows bounded by (#peers *
	// #unique unknown payees seen); in practice tiny.
	static std::map<std::pair<NodeId, uint160>, int64_t> mWeAskedForPayee;

	std::pair<NodeId, uint160> key(pnode->GetId(), uint160(keyId));
	int64_t now = GetTime();

	std::map<std::pair<NodeId, uint160>, int64_t>::iterator it = mWeAskedForPayee.find(key);

	if (it != mWeAskedForPayee.end() && now < it->second)
	{
		// Already asked this peer for this payee recently
		return false;
	}

	mWeAskedForPayee[key] = now + MN_PAYEE_FETCH_COOLDOWN_SECONDS;

	LogPrintf("CMasternodeMan::RequestMissingPayeeFromPeer - peer=%s payee=%s\n",
			  pnode->addr.ToString(),
			  CBitcoinAddress(dest).ToString());

	// dseg with empty CTxIn requests the peer's full mn list
	pnode->PushMessage("dseg", CTxIn());

	return true;
}

std::vector<CMnPaymentSnapshotEntry> CMasternodeMan::GetQueuePaymentSnapshot() const
{
	// v2.0.0.8 M1Q spec S18.1: capture every MN's chain-derived payment
	// state under a SINGLE cs acquisition, so the queue simulation runs
	// against a coherent, immutable snapshot and never re-enters the lock.
	LOCK(cs);

	std::vector<CMnPaymentSnapshotEntry> result;
	result.reserve(vMasternodes.size());

	for (std::vector<CMasternode>::const_iterator it = vMasternodes.begin();
		 it != vMasternodes.end(); ++it)
	{
		const CMasternode &mn = *it;

		CMnPaymentSnapshotEntry e;
		e.vin = mn.vin.prevout;
		e.payeeScript = GetScriptForDestination(mn.pubkey.GetID());
		e.confirmedHeight = mn.GetCollateralConfirmedHeight();

		std::map<COutPoint, int>::const_iterator pit = mapLastPaidHeight.find(mn.vin.prevout);
		if (pit != mapLastPaidHeight.end())
		{
			e.hasPaid = true;
			e.paidHeight = pit->second;
		}
		else
		{
			e.hasPaid = false;
			e.paidHeight = 0;
		}

		result.push_back(e);
	}

	return result;
}

// v2.0.0.9 rc9 (review 3.1, A6): the payee script of a block's MASTERNODE-SLOT
// output, or an empty script if the block has none.  Same index rule as
// CheckBlock and the OnBlockAccepted hook in CBlock::SetBestChain:
//   PoS: coinstake vtx[1]; 4 outputs -> vout[2], 5 outputs (split stake) -> vout[3]
//   PoW: coinbase vtx[0]; vout[1]
// The script is normalised through ExtractDestination so it compares equal to
// GetScriptForDestination(mn.pubkey.GetID()).  Last-paid tracking must read
// ONLY this output: a coinstake's stake-return outputs can pay a collateral
// address too (an operator staking from it), and crediting those recorded the
// wrong masternode as paid.
static CScript GetMasternodeSlotPayee(const CBlock& block)
{
	const bool fIsPoS = block.IsProofOfStake();
	const CTransaction* paymentTx = NULL;

	if (fIsPoS && block.vtx.size() >= 2)
	{
		paymentTx = &block.vtx[1];
	}
	else if (block.vtx.size() >= 1)
	{
		paymentTx = &block.vtx[0];
	}
	else
	{
		return CScript();
	}

	int nMnSlotIdx = -1;

	if (fIsPoS)
	{
		if (paymentTx->vout.size() == 4)
			nMnSlotIdx = 2;
		else if (paymentTx->vout.size() == 5)
			nMnSlotIdx = 3;
	}
	else
	{
		if (paymentTx->vout.size() >= 2)
			nMnSlotIdx = 1;
	}

	if (nMnSlotIdx <= 0 || nMnSlotIdx >= (int)paymentTx->vout.size())
	{
		return CScript();
	}

	const CTxOut& out = paymentTx->vout[nMnSlotIdx];

	if (out.nValue == 0)
	{
		return CScript();
	}

	CTxDestination dest;

	if (!ExtractDestination(out.scriptPubKey, dest))
	{
		return CScript();
	}

	return GetScriptForDestination(dest);
}

void CMasternodeMan::OnBlockConnected(const CBlock& block, int nBlockHeight)
{
	const CScript slotPayee = GetMasternodeSlotPayee(block);

	if (slotPayee.empty())
	{
		return;
	}

	// v2.0.0.9 rc9 (review 3.1/3.2, A6): credit EVERY masternode whose payee
	// script is the slot payee (two masternodes can share a collateral
	// address), and write nLastPaid under cs.  nLastPaid is NOT display-only:
	// FindOldestNotInVec ranks by it (SecondsSincePayment), so it is the live
	// mainnet payee pick before activation.
	LOCK(cs);

	for (CMasternode& mn : vMasternodes)
	{
		if (GetScriptForDestination(mn.pubkey.GetID()) != slotPayee)
		{
			continue;
		}

		mapLastPaidHeight[mn.vin.prevout] = nBlockHeight;
		mn.nLastPaid = block.GetBlockTime();

		LogPrint("masternode", "CMasternodeMan::OnBlockConnected -- MN %s paid at height %d\n",
				  mn.vin.prevout.ToString(), nBlockHeight);
	}
}

void CMasternodeMan::OnBlockDisconnected(const CBlock& block, int nBlockHeight)
{
	const CScript slotPayee = GetMasternodeSlotPayee(block);

	if (slotPayee.empty())
	{
		return;
	}

	// v2.0.0.9 rc9 (review 2.7, C4): walk from the disconnected block's PARENT.
	// Reorganize disconnects before SetBestChain moves pindexBest, so a walk
	// from pindexBest started at the old tip and found the very block being
	// disconnected.  Blocks are disconnected from the top down, so each
	// recompute starts below everything already removed.
	const CBlockIndex* pindexFrom = NULL;
	uint256 hashBlock = block.GetHash();
	std::map<uint256, CBlockIndex*>::iterator mi = mapBlockIndex.find(hashBlock);

	if (mi != mapBlockIndex.end() && mi->second != NULL)
	{
		pindexFrom = mi->second->pprev;
	}
	else
	{
		LogPrintf("CMasternodeMan::OnBlockDisconnected -- block %s not in index; "
				  "cannot recompute last-paid heights\n", hashBlock.ToString());
		return;
	}

	// Collect the masternodes whose cached last-paid block is this one.
	// Disconnecting an earlier payment block has no effect on the most-recent
	// record.  Copies are taken under cs and the (disk-reading) walks run after
	// it is released, so no pointer into vMasternodes is held across them.
	std::vector<std::pair<COutPoint, CScript> > vRecompute;

	{
		LOCK(cs);

		for (CMasternode& mn : vMasternodes)
		{
			if (GetScriptForDestination(mn.pubkey.GetID()) != slotPayee)
			{
				continue;
			}

			std::map<COutPoint, int>::iterator it = mapLastPaidHeight.find(mn.vin.prevout);

			if (it == mapLastPaidHeight.end() || it->second != nBlockHeight)
			{
				continue;
			}

			vRecompute.push_back(std::make_pair(mn.vin.prevout, slotPayee));
		}
	}

	for (const std::pair<COutPoint, CScript>& entry : vRecompute)
	{
		LogPrintf("CMasternodeMan::OnBlockDisconnected -- recomputing lastPaidHeight "
				  "for MN %s (was %d)\n",
				  entry.first.ToString(), nBlockHeight);

		RecomputeLastPaidHeightFor(entry.first, entry.second, pindexFrom);
	}
}

void CMasternodeMan::RecomputeLastPaidHeight(CMasternode* mn, const CBlockIndex* pindexFrom)
{
	if (mn == NULL)
	{
		return;
	}

	COutPoint outpoint;
	CScript mnScript;

	{
		LOCK(cs);
		outpoint = mn->vin.prevout;
		mnScript = GetScriptForDestination(mn->pubkey.GetID());
	}

	RecomputeLastPaidHeightFor(outpoint, mnScript, pindexFrom);
}

// Walk back from pindexFrom (default: the tip) for the most recent block whose
// MASTERNODE-SLOT output pays mnScript.
//
// History (v2.0.0.8 PB-6): the walk used to be bounded by
// nLastPaidHeightScannedTo, which made it miss payments deeper than a shallow
// recent window; it is bounded by MAX_LASTPAID_SCAN_DEPTH instead.  It stops at
// the first payment found, so an active MN costs ~(fleet size) block reads; a
// never-paid MN costs the full MAX_LASTPAID_SCAN_DEPTH reads (and Add() calls
// this while holding cs -- review 3.9 / V11).
//
// v2.0.0.9 rc9 (review 3.1, A6): match ONLY the masternode-slot output
// (GetMasternodeSlotPayee), not any output paying the address.
void CMasternodeMan::RecomputeLastPaidHeightFor(const COutPoint& outpoint, const CScript& mnScript,
                                                const CBlockIndex* pindexFrom)
{
	if (pindexBest == NULL)
	{
		return;
	}

	const CBlockIndex* pindex = (pindexFrom != NULL) ? pindexFrom : pindexBest;
	int nWalked = 0;

	while (pindex != NULL && nWalked < MAX_LASTPAID_SCAN_DEPTH)
	{
		CBlock block;

		if (block.ReadFromDisk(pindex) && GetMasternodeSlotPayee(block) == mnScript)
		{
			{
				LOCK(cs);
				mapLastPaidHeight[outpoint] = pindex->nHeight;
			}

			LogPrintf("CMasternodeMan::RecomputeLastPaidHeight -- found MN %s at height %d "
					  "(walked %d blocks)\n",
					  outpoint.ToString(), pindex->nHeight, nWalked);

			return;
		}

		pindex = pindex->pprev;
		nWalked++;
	}

	// Not found within MAX_LASTPAID_SCAN_DEPTH blocks.  Remove the entry so the
	// MN is treated as "never paid in our window" (longest-ago-paid for the
	// vote-queue simulation).
	{
		LOCK(cs);
		mapLastPaidHeight.erase(outpoint);
	}

	LogPrintf("CMasternodeMan::RecomputeLastPaidHeight -- MN %s not found within %d blocks\n",
			  outpoint.ToString(), MAX_LASTPAID_SCAN_DEPTH);
}

// v2.0.0.9 blindness guard: does the chain know masternodes that we do not?
//
// WHY THIS EXISTS.  vMasternodes has exactly one insertion point -- gossip.
// Every ENTRY in it is chain-verified, but the SET is not: a node can verify
// everything it knows about and has no way to know what it is missing.
// CountVotingEligible() counts that set, so a short roster produces a false
// "below floor", and the rescue then turns that private error into a public,
// final payment.
//
// Observed 2026-09-22: a node logged "below floor: only 4 eligible voters" with
// a fully healthy 7-masternode fleet and minted 13 devops blocks in ~60 minutes.
// 1,300 XDN diverted from masternodes, and every other node accepted it, because
// validation is deliberately permissive here (FINDING-2026-009).
//
// mapHistoricalPayees records payees as blocks became the tip.  A payee in
// there was paid on a chain this node followed.  (v2.0.0.9 rc9, review 2 1.A5:
// not strictly "committed" -- entries are not removed on reorg, so a payee from
// a since-orphaned branch can remain.)  If it is recent, and we have never held
// an entry for it, our roster is very likely short.
//
// >>> THIS MUST NEVER VETO THE RESCUE, ONLY DELAY IT. <<<  A veto is
// FINDING-2026-011 returning: if the masternodes we are missing are genuinely
// GONE, we will never learn them, the condition never clears, and the chain
// dies.  The caller applies a bounded delay and then proceeds regardless.
//
// Note what this does NOT do: it is not a roster, and not a denominator.  Chain
// history cannot supply either, because DEPARTURE IS NOT A CHAIN EVENT -- a
// masternode that switches off keeps its collateral and lingers in chain history
// for the whole scan window.  Sizing a quorum from it would make consensus
// impossible for weeks after a large shutdown.  It answers only the narrow
// question "am I seeing everything?", which it can answer soundly.
// >>> WHY THIS IS SPLIT IN TWO (scan + flag). <<<
//
// The SCAN (RefreshRosterCompleteness) runs in ThreadCheckMNenginePool every
// ROSTER_REFRESH_SECONDS (30 s) and publishes a flag; the PRODUCER
// (ShouldMintRescueBlock, called from CreateNewBlock / CreateCoinStake) only
// reads the flag, lock-free.  Blindness changes over minutes, so a 30-second
// refresh is far finer than needed.
//
// v2.0.0.9 rc9 (review 2 1.A10): the ORIGINAL reason given here is out of date.
// It said the scan must never run under cs_main because GetQueuePaymentSnapshot()
// created a cs -> cs_main edge (the 2026-05-31 ABBA wedge pattern).  Since rc7
// the canonical order is cs_main -> mnodeman.cs and BroadcastQueue (the only
// caller of GetQueuePaymentSnapshot) is always entered with cs_main held (see
// mnengine.cpp), so that edge is gone.  The split is still the right design: the
// scan takes only cs, and the producer path never waits on mnodeman.cs.
static std::atomic<bool> fRosterIncomplete(false);

bool CMasternodeMan::IsRosterLikelyIncomplete()
{
	// Lock-free by design -- see the note above.  Safe to call with cs_main held.
	return fRosterIncomplete.load();
}

// v2.0.0.9 FIX (R6 Phase 2, 2026-10-07): rebuild setEverKnownPayees from the
// masternodes we already hold.
//
// >>> WHY THIS EXISTS AT ALL. <<<
//
// setEverKnownPayees was only ever populated in Add(), on the one path that
// pushes into vMasternodes. But mncache.dat is restored by Unserialize(), which
// does READWRITE(vMasternodes) DIRECTLY and never goes near Add(). So after any
// restart the node held its full roster with an EMPTY ever-known set -- every
// payee the chain showed looked like a masternode it had never held.
//
// It could not self-correct either: those masternodes are already in the list,
// so their subsequent dsee messages take the UPDATE path, which never calls
// Add(). The node stayed blind for the life of the process.
//
// Observed on BOTH testnet nodes at R6 Phase 2, 17 seconds after activation:
//   "chain paid a masternode at height 1996 that we have never held an entry
//    for; our list of 7 is incomplete"
// while getdeploymentstatus reported 7 of 7 known and voting-eligible.
//
// The consequence is the inverse of the guard's purpose: a permanently blind
// node would delay EVERY rescue by ROSTER_BLIND_RESCUE_DELAY_SECS, forever.
//
// The activation gate added earlier hid this -- below the activation height the
// scan returns before testing anything, so R6 Phase 1 step 5 passed in silence
// and looked like a clean bill of health. It was masking a second fault.
//
// Called after the cache load in init.cpp, and safe to call again at any time.
void CMasternodeMan::RebuildEverKnownPayees()
{
	LOCK(cs);

	int nAdded = 0;

	for(CMasternode& mn : vMasternodes)
	{
		if (setEverKnownPayees.insert(GetScriptForDestination(mn.pubkey.GetID())).second)
		{
			nAdded++;
		}
	}

	LogPrintf("CMasternodeMan::RebuildEverKnownPayees -- seeded %d payee(s) from %d "
			  "cached masternode(s)\n", nAdded, (int)vMasternodes.size());
}

void CMasternodeMan::RefreshRosterCompleteness()
{
	if (pindexBest == NULL)
	{
		fRosterIncomplete.store(false);

		return;
	}

	// v2.0.0.9 FIX (testnet R6 phase 1, 2026-10-03): only meaningful once voted
	// consensus is active.
	//
	// The guard exists solely to stop a blind node minting a rescue block, and
	// ShouldMintRescueBlock() returns false below the activation height anyway.
	// Computing it earlier is not just pointless, it is WRONG: before any
	// masternode is registered the masternode slot pays devops, those payees are
	// recorded by OnBlockAccepted() like any other, and setEverKnownPayees is
	// empty -- so every block looked like a masternode we had never held and the
	// detector latched on permanently.
	//
	// Observed: "roster still looks short" every 2 minutes from block 1 on a
	// fresh chain with no masternodes yet registered.
	if (pindexBest->nHeight < GetEffectiveVotedConsensusActivationHeight())
	{
		fRosterIncomplete.store(false);

		return;
	}

	// The devops address is NEVER evidence of a masternode we are missing.
	//
	// OnBlockAccepted() records whatever occupies the masternode slot, and a
	// RESCUE block puts devops there.  Without this, one rescue block would make
	// the node consider itself blind for the whole completeness window -- adding
	// the 10-minute delay to every subsequent rescue, which is the opposite of
	// what this guard is for.
	CScript devopsScript;

	{
		CDigitalNoteAddress devopsAddress(
			getDevelopersAdressForHeight(pindexBest->nHeight, pindexBest->GetBlockTime()));

		if (devopsAddress.IsValid())
		{
			devopsScript = GetScriptForDestination(devopsAddress.Get());
		}
	}

	int nWindowStart = pindexBest->nHeight - ROSTER_COMPLETENESS_WINDOW;

	LOCK(cs);

	for(std::map<CScript, int>::const_iterator it = mapHistoricalPayees.begin();
		it != mapHistoricalPayees.end(); ++it)
	{
		if (it->second < nWindowStart)
		{
			continue;   // too old to say anything about the fleet as it is now
		}

		if (setEverKnownPayees.count(it->first) > 0)
		{
			continue;   // we have held this one; if it is gone now, that is fine
		}

		if (!devopsScript.empty() && it->first == devopsScript)
		{
			continue;   // devops in the masternode slot = a rescue block, not a peer we are missing
		}

		if (!fRosterIncomplete.load())
		{
			LogPrintf("CMasternodeMan::RefreshRosterCompleteness -- chain paid a masternode "
					  "at height %d that we have never held an entry for; our list of %d "
					  "is incomplete\n", it->second, (int)vMasternodes.size());
		}

		fRosterIncomplete.store(true);

		return;
	}

	fRosterIncomplete.store(false);
}

void CMasternodeMan::PopulateLastPaidHeightCache()
{
	if (pindexBest == NULL)
	{
		LogPrintf("CMasternodeMan::PopulateLastPaidHeightCache -- no chain loaded yet, skipping\n");
		return;
	}

	int64_t nStartTime = GetTimeMillis();
	int nStartHeight = pindexBest->nHeight;
	int nWalked = 0;
	int nFound = 0;

	// Snapshot of MN identities we still need to find a payment for.
	// Keyed by COutPoint; CScript is the payee script we'll match against
	// block outputs.  Storing scripts directly avoids re-deriving them on
	// every output we look at.
	std::map<COutPoint, CScript> stillNeeded;

	{
		LOCK(cs);

		for (CMasternode& mn : vMasternodes)
		{
			// Only populate for enabled MNs.  Disabled MNs that have never
			// been paid will get entries lazily on their next dsee + payment.
			if (!mn.IsEnabled())
			{
				continue;
			}

			stillNeeded[mn.vin.prevout] = GetScriptForDestination(mn.pubkey.GetID());
		}
	}

	if (stillNeeded.empty())
	{
		LogPrintf("CMasternodeMan::PopulateLastPaidHeightCache -- no enabled MNs to scan for\n");

		// On a fresh resync vMasternodes is empty at startup (no mncache.dat
		// entries -- init loads mncache.dat before calling this -- and dseg
		// gossip not yet received), so no MNs are "needed"
		// from the walkback's perspective and it returns immediately.  This
		// is the EXPECTED path on a fresh resync -- mapHistoricalPayees gets
		// populated incrementally by OnBlockAccepted as each block is
		// applied during catchup.  Emit a clear log line so this expected
		// state is distinguishable from "the walkback failed" in diagnostics.
		LogPrintf("CMasternodeMan::PopulateLastPaidHeightCache -- walkback skipped, "
				  "mapHistoricalPayees will be populated incrementally by OnBlockAccepted "
				  "(normal on fresh resync with empty vMasternodes)\n");

		LOCK(cs);
		nLastPaidHeightScannedTo = nStartHeight;
		return;
	}

	LogPrintf("CMasternodeMan::PopulateLastPaidHeightCache -- scanning back from height %d "
			  "for %u enabled MNs (max depth %d blocks)\n",
			  nStartHeight, (unsigned)stillNeeded.size(), MAX_LASTPAID_SCAN_DEPTH);

	// v2.0.0.8 UAT-4: blocks we will walk, used for the progress display.
	// The walk does NOT stop once every MN is found -- it keeps going to fill
	// mapHistoricalPayees -- so it runs to this cap unless the chain is shorter.
	int nProgressDenom = MAX_LASTPAID_SCAN_DEPTH;

	// v2.0.0.8 UAT-4: emit an initial splash message so the user sees
	// activity even before the first 100-block tick.  The Qt splash's
	// transparent region goes black if no paint events arrive for a few
	// hundred ms; the periodic InitMessage in the loop body keeps the
	// splash repainting throughout the walk.
	uiInterface.InitMessage(strprintf("MN cache: 0/%d", nProgressDenom));

	CBlockIndex* pindex = pindexBest;

	while (pindex != NULL && nWalked < MAX_LASTPAID_SCAN_DEPTH)
	{
		// v2.0.0.8 UAT-4: throttled progress emit.  Every 100 blocks is
		// frequent enough to keep the splash alive (Qt collapses redundant
		// repaints) and infrequent enough that the InitMessage calls
		// themselves don't add measurable overhead to the walk.
		if ((nWalked % 100) == 0 && nWalked > 0)
		{
			uiInterface.InitMessage(strprintf("MN cache: %d/%d", nWalked, nProgressDenom));
		}

		CBlock block;

		if (!block.ReadFromDisk(pindex))
		{
			pindex = pindex->pprev;
			nWalked++;
			continue;
		}

		const CTransaction* paymentTx = NULL;

		if (block.IsProofOfStake() && block.vtx.size() >= 2)
		{
			paymentTx = &block.vtx[1];
		}
		else if (block.vtx.size() >= 1)
		{
			paymentTx = &block.vtx[0];
		}

		if (paymentTx != NULL)
		{
			// v2.0.0.8 PB-PAYEEDET Tier 2: identify the MN payment slot's
			// payee and record it in the chain-derived historical attestation
			// map.  Slot index mirrors CheckBlock's logic:
			//   PoW coinbase (3 outs):  vout[1]
			//   PoS coinstake (4 outs): vout[2]
			//   PoS coinstake (5 outs, split stake): vout[3]
			int nMnSlotIdx = -1;

			if (block.IsProofOfStake())
			{
				if (paymentTx->vout.size() == 4)
					nMnSlotIdx = 2;
				else if (paymentTx->vout.size() == 5)
					nMnSlotIdx = 3;
			}
			else
			{
				if (paymentTx->vout.size() >= 2)
					nMnSlotIdx = 1;
			}

			if (nMnSlotIdx > 0 && nMnSlotIdx < (int)paymentTx->vout.size())
			{
				CScript mnPayeeScript = paymentTx->vout[nMnSlotIdx].scriptPubKey;

				if (!mnPayeeScript.empty())
				{
					LOCK(cs);
					std::map<CScript, int>::iterator hpIt = mapHistoricalPayees.find(mnPayeeScript);

					if (hpIt == mapHistoricalPayees.end())
					{
						mapHistoricalPayees[mnPayeeScript] = pindex->nHeight;
					}
					else if (pindex->nHeight > hpIt->second)
					{
						hpIt->second = pindex->nHeight;
					}
				}
			}

			// Tier 1: populate mapLastPaidHeight for the enabled MNs still
			// needed.  v2.0.0.9 rc9 (review 3.1/3.2, A6): match ONLY the
			// masternode-slot output (GetMasternodeSlotPayee), and record EVERY
			// needed MN with that payee script (two MNs can share a collateral
			// address).  It used to credit the first output paying any needed
			// MN's address, including a stake returned to a collateral address.
			if (!stillNeeded.empty())
			{
				const CScript slotPayee = GetMasternodeSlotPayee(block);

				if (!slotPayee.empty())
				{
					// Linear scan of stillNeeded -- with ~30 MNs this is trivial.
					for (std::map<COutPoint, CScript>::iterator it = stillNeeded.begin();
						 it != stillNeeded.end(); )
					{
						if (it->second == slotPayee)
						{
							{
								LOCK(cs);
								mapLastPaidHeight[it->first] = pindex->nHeight;
							}

							stillNeeded.erase(it++);
							nFound++;
						}
						else
						{
							++it;
						}
					}
				}
			}
		}

		pindex = pindex->pprev;
		nWalked++;
	}

	{
		LOCK(cs);
		nLastPaidHeightScannedTo = (pindex == NULL) ? 0 : pindex->nHeight;
	}

	int64_t nElapsedMs = GetTimeMillis() - nStartTime;

	LogPrintf("CMasternodeMan::PopulateLastPaidHeightCache -- done.  Walked %d blocks, "
			  "found %d MNs, %u still needed, elapsed %dms\n",
			  nWalked, nFound,
			  (unsigned)stillNeeded.size(),
			  (int)nElapsedMs);

	// Summary line for the chain-derived historical attestation map.
	// Distinct from the Tier 1 ("found N MNs") summary above -- this counts
	// UNIQUE PAYEE SCRIPTS the walk recorded, a superset of the MN
	// identities Tier 1 was looking for (covers decommissioned MNs etc.).
	{
		LOCK(cs);
		LogPrintf("CMasternodeMan::PopulateLastPaidHeightCache -- populated "
				  "mapHistoricalPayees with %u unique payee scripts from %d walked blocks\n",
				  (unsigned)mapHistoricalPayees.size(), nWalked);
	}

	if (!stillNeeded.empty())
	{
		LogPrintf("CMasternodeMan::PopulateLastPaidHeightCache -- %u MNs not seen in scanned "
				  "range; treated as longest-ago-paid\n",
				  (unsigned)stillNeeded.size());
	}
}

// FINDING-2026-008: CMasternodeMan::FindOldestNotInVecChainDerived() was
// DELETED 2026-08-07.  Vestigial scaffolding from the reverted PB-INFLIGHT /
// PB-16 experiment: zero callers, and all six live payee-selection sites use
// the legacy 2-arg FindOldestNotInVec.  The capability it was built to host --
// deterministic, chain-derived eligibility -- shipped instead via
// CMasternode::IsVotingEligible(nReferenceHeight).  Its PB-INFLIGHT revert
// note was relocated verbatim to cmasternodevotetracker.cpp, above
// ProcessMessageMasternodeVote().

// ===========================================================================

unsigned int CMasternodeMan::GetSerializeSize(int nType, int nVersion) const
{
	CSerActionGetSerializeSize ser_action;
	unsigned int nSerSize = 0;
	ser_streamplaceholder s;

	s.nType = nType;
	s.nVersion = nVersion;
	
	// serialized format:
	// * version byte (currently 0)
	// * masternodes vector
	{
		LOCK(cs);

		unsigned char nVersion = 0;
		READWRITE(nVersion);
		READWRITE(vMasternodes);
		READWRITE(mAskedUsForMasternodeList);
		READWRITE(mWeAskedForMasternodeList);
		READWRITE(mWeAskedForMasternodeListEntry);
		READWRITE(nDsqCount);
	}
	
	return nSerSize;
}

template<typename Stream>
void CMasternodeMan::Serialize(Stream& s, int nType, int nVersion) const
{
	CSerActionSerialize ser_action;
	unsigned int nSerSize = 0;
	
	// serialized format:
	// * version byte (currently 0)
	// * masternodes vector
	{
		LOCK(cs);

		unsigned char nVersion = 0;
		READWRITE(nVersion);
		READWRITE(vMasternodes);
		READWRITE(mAskedUsForMasternodeList);
		READWRITE(mWeAskedForMasternodeList);
		READWRITE(mWeAskedForMasternodeListEntry);
		READWRITE(nDsqCount);
	}
}

template<typename Stream>
void CMasternodeMan::Unserialize(Stream& s, int nType, int nVersion)
{
	CSerActionUnserialize ser_action;
	unsigned int nSerSize = 0;
	
	// serialized format:
	// * version byte (currently 0)
	// * masternodes vector
	{
		LOCK(cs);

		unsigned char nVersion = 0;
		READWRITE(nVersion);
		READWRITE(vMasternodes);
		READWRITE(mAskedUsForMasternodeList);
		READWRITE(mWeAskedForMasternodeList);
		READWRITE(mWeAskedForMasternodeListEntry);
		READWRITE(nDsqCount);
	}
}

template void CMasternodeMan::Serialize<CDataStream>(CDataStream& s, int nType, int nVersion) const;
template void CMasternodeMan::Unserialize<CDataStream>(CDataStream& s, int nType, int nVersion);

