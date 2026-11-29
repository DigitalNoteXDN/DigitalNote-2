#include "compat.h"

#include <boost/lexical_cast.hpp>

#include "util.h"
#include "cvalidationstate.h"
#include "mining.h"
#include "main_extern.h"
#include "cblockindex.h"
#include "main.h"
#include "serialize.h"
#include "hash.h"
#include "init.h"
#include "masternode.h"
#include "masternodeman.h"
#include "masternode_extern.h"
#include "ctxout.h"
#include "cmnenginepool.h"
#include "mnengine_extern.h"
#include "thread.h"
#include "cdatastream.h"

#include "cmasternode.h"

CMasternode::CMasternode()
{
	LOCK(cs);

	vin = CTxIn();
	addr = CService();
	pubkey = CPubKey();
	pubkey2 = CPubKey();
	sig = std::vector<unsigned char>();
	activeState = MASTERNODE_ENABLED;
	sigTime = GetAdjustedTime();
	lastDseep = 0;
	lastTimeSeen = 0;
	cacheInputAge = 0;
	cacheInputAgeBlock = 0;
	unitTest = false;
	allowFreeTx = true;
	protocolVersion = MIN_PEER_PROTO_VERSION;
	nAttestedVersion = 0;   // v2.0.0.9: 0 = never attested
	nAttestedTime = 0;
	nLastDsq = 0;
	donationAddress = CScript();
	donationPercentage = 0;
	nVote = 0;
	lastVote = 0;
	nScanningErrorCount = 0;
	nLastScanningErrorBlockHeight = 0;
	//mark last paid as current for new entries
	nLastPaid = GetAdjustedTime();
	isPortOpen = true;
	isOldNode = true;
}

CMasternode::CMasternode(const CMasternode& other)
{
	LOCK(cs);

	vin = other.vin;
	addr = other.addr;
	pubkey = other.pubkey;
	pubkey2 = other.pubkey2;
	sig = other.sig;
	activeState = other.activeState;
	sigTime = other.sigTime;
	lastDseep = other.lastDseep;
	lastTimeSeen = other.lastTimeSeen;
	cacheInputAge = other.cacheInputAge;
	cacheInputAgeBlock = other.cacheInputAgeBlock;
	unitTest = other.unitTest;
	allowFreeTx = other.allowFreeTx;
	protocolVersion = other.protocolVersion;
	nAttestedVersion = other.nAttestedVersion;
	nAttestedTime = other.nAttestedTime;
	nLastDsq = other.nLastDsq;
	donationAddress = other.donationAddress;
	donationPercentage = other.donationPercentage;
	nVote = other.nVote;
	lastVote = other.lastVote;
	nScanningErrorCount = other.nScanningErrorCount;
	nLastScanningErrorBlockHeight = other.nLastScanningErrorBlockHeight;
	nLastPaid = other.nLastPaid; // copy actual last paid time
	isPortOpen = other.isPortOpen;
	isOldNode = other.isOldNode;
}

CMasternode::CMasternode(CService newAddr, CTxIn newVin, CPubKey newPubkey, std::vector<unsigned char> newSig, int64_t newSigTime, CPubKey newPubkey2,
		int protocolVersionIn, CScript newDonationAddress, int newDonationPercentage)
{
	LOCK(cs);

	vin = newVin;
	addr = newAddr;
	pubkey = newPubkey;
	pubkey2 = newPubkey2;
	sig = newSig;
	activeState = MASTERNODE_ENABLED;
	sigTime = newSigTime;
	lastDseep = 0;
	lastTimeSeen = 0;
	cacheInputAge = 0;
	cacheInputAgeBlock = 0;
	unitTest = false;
	allowFreeTx = true;
	protocolVersion = protocolVersionIn;
	nAttestedVersion = 0;   // v2.0.0.9: not attested until the MN says so
	nAttestedTime = 0;
	nLastDsq = 0;
	donationAddress = newDonationAddress;
	donationPercentage = newDonationPercentage;
	nVote = 0;
	lastVote = 0;
	nScanningErrorCount = 0;
	nLastScanningErrorBlockHeight = 0;
	nLastPaid = GetAdjustedTime();
	isPortOpen = true;
	isOldNode = true;
}

void CMasternode::swap(CMasternode& first, CMasternode& second) // nothrow
{
	// by swapping the members of two classes,
	// the two classes are effectively swapped
	std::swap(first.vin, second.vin);
	std::swap(first.addr, second.addr);
	std::swap(first.pubkey, second.pubkey);
	std::swap(first.pubkey2, second.pubkey2);
	std::swap(first.sig, second.sig);
	std::swap(first.activeState, second.activeState);
	std::swap(first.sigTime, second.sigTime);
	std::swap(first.lastDseep, second.lastDseep);
	std::swap(first.lastTimeSeen, second.lastTimeSeen);
	std::swap(first.cacheInputAge, second.cacheInputAge);
	std::swap(first.cacheInputAgeBlock, second.cacheInputAgeBlock);
	std::swap(first.unitTest, second.unitTest);
	std::swap(first.allowFreeTx, second.allowFreeTx);
	std::swap(first.protocolVersion, second.protocolVersion);
	std::swap(first.nAttestedVersion, second.nAttestedVersion);
	std::swap(first.nAttestedTime, second.nAttestedTime);
	std::swap(first.nLastDsq, second.nLastDsq);
	std::swap(first.donationAddress, second.donationAddress);
	std::swap(first.donationPercentage, second.donationPercentage);
	std::swap(first.nVote, second.nVote);
	std::swap(first.lastVote, second.lastVote);
	std::swap(first.nScanningErrorCount, second.nScanningErrorCount);
	std::swap(first.nLastScanningErrorBlockHeight, second.nLastScanningErrorBlockHeight);
	std::swap(first.nLastPaid, second.nLastPaid);
	std::swap(first.isPortOpen, second.isPortOpen);
	std::swap(first.isOldNode, second.isOldNode);
}

CMasternode& CMasternode::operator=(CMasternode from)
{
	this->swap(*this, from);
	
	return *this;
}

bool operator==(const CMasternode& a, const CMasternode& b)
{
	return a.vin == b.vin;
}

bool operator!=(const CMasternode& a, const CMasternode& b)
{
	return !(a.vin == b.vin);
}

//
// Deterministically calculate a given "score" for a masternode depending on how close it's hash is to
// the proof of work for that block. The further away they are the better.
// v2.0.0.9 rc9 note (review 2 2.#9): this score does NOT choose who gets paid.
// It feeds InstantX rank and the masternode list display; payees come from
// FindOldestNotInVec (pre-activation) or the voted queue (post-activation).
//
uint256 CMasternode::CalculateScore(int mod, int64_t nBlockHeight)
{
	if(pindexBest == NULL)
	{
		return 0;
	}

	uint256 hash = 0;
	uint256 aux = vin.prevout.hash + vin.prevout.n;

	if(!GetBlockHash(hash, nBlockHeight))
	{
		return 0;
	}

	uint256 hash2 = Hash(BEGIN(hash), END(hash));
	uint256 hash3 = Hash(BEGIN(hash), END(hash), BEGIN(aux), END(aux));

	uint256 r = (hash3 > hash2 ? hash3 - hash2 : hash2 - hash3);

	return r;
}

int64_t CMasternode::SecondsSincePayment()
{
	return (GetAdjustedTime() - nLastPaid);
}

void CMasternode::UpdateLastSeen(int64_t override)
{
	if(override == 0)
	{
		lastTimeSeen = GetAdjustedTime();
	}
	else
	{
		lastTimeSeen = override;
	}
}

void CMasternode::ChangePortStatus(bool status)
{
	isPortOpen = status;
}

void CMasternode::ChangeNodeStatus(bool status)
{
	isOldNode = status;
}

uint64_t CMasternode::SliceHash(uint256& hash, int slice)
{
	uint64_t n = 0;
	
	memcpy(&n, (uint8_t*)&hash + slice*8, 8);
	
	return n;
}

void CMasternode::Check()
{
	if(ShutdownRequested())
	{
		return;
	}

	//TODO: Random segfault with this line removed
	TRY_LOCK(cs_main, lockRecv);

	if(!lockRecv)
	{
		return;
	}

	//once spent, stop doing the checks
	if(activeState == MASTERNODE_VIN_SPENT)
	{
		return;
	}

	// v2.0.0.9 rc12: a lastTimeSeen in the future (for example from
	// mncache.dat) is set to now, so expiry and removal run on schedule.
	const int64_t nNow = GetAdjustedTime();

	if(lastTimeSeen > nNow)
	{
		lastTimeSeen = nNow;
	}

	if(!UpdatedWithin(MASTERNODE_REMOVAL_SECONDS))
	{
		activeState = MASTERNODE_REMOVE;
		
		return;
	}

	if(!UpdatedWithin(MASTERNODE_EXPIRATION_SECONDS))
	{
		activeState = MASTERNODE_EXPIRED;
		
		return;
	}

	if(!unitTest)
	{
		CValidationState state;
		CTransaction tx = CTransaction();
		CTxOut vout = CTxOut(MNengine_POOL_MAX, mnEnginePool.collateralPubKey);
		
		tx.vin.push_back(vin);
		tx.vout.push_back(vout);

		if(!AcceptableInputs(mempool, tx, false, NULL))
		{
			activeState = MASTERNODE_VIN_SPENT;
			
			return;
		}
	}

	activeState = MASTERNODE_ENABLED; // OK
}

bool CMasternode::UpdatedWithin(int seconds)
{
	// LogPrintf("UpdatedWithin %d, %d --  %d \n", GetAdjustedTime() , lastTimeSeen, (GetAdjustedTime() - lastTimeSeen) < seconds);

	return (GetAdjustedTime() - lastTimeSeen) < seconds;
}

void CMasternode::Disable()
{
	lastTimeSeen = 0;
}

bool CMasternode::IsEnabled()
{
	// v2.0.0.9 W-12 / W-13: enabled means the masternode is ALIVE -- nothing else.
	//
	// This was:   return isPortOpen && activeState == MASTERNODE_ENABLED;
	//
	// isPortOpen was set by the RECEIVING node doing a blocking CheckNode()
	// connect to the masternode's announced address, in the dsee update path.
	// That measured THIS node's connectivity, not the masternode's: an
	// IPv4-only node can never connect to an IPv6 address, so every IPv6
	// masternode that changed address was marked disabled by every IPv4-only
	// node -- not relayed, not served in dseg, not paid.  It stranded 5 IPv6
	// masternodes during the 2026-09-21 host migration while all 15 IPv4 ones
	// moved cleanly.
	//
	// Liveness is already established by signed dseep pings (activeState goes
	// EXPIRED without them).  And the check was trivially bypassed anyway: the
	// NEW-ENTRY path never ran CheckNode and isPortOpen defaults to true, so any
	// masternode could dodge it by letting its entry expire and re-registering.
	// It stopped honest IPv6 nodes while never stopping a dishonest one.  Real
	// proof-of-service is v3 work (DIP3-style PoSe), not a receiver-local probe.
	//
	// WHY HERE and not only at the CheckNode call: isPortOpen is PERSISTED in
	// mncache.dat and this was its only semantic reader.  Deleting the check
	// alone would have left every entry cached as false by an older build --
	// exactly the stranded IPv6 masternodes -- disabled forever, since nothing
	// would ever write true to it again.  Not reading it is the complete fix.
	//
	// W-13 falls out of this: Status() reports activeState, and IsEnabled() is
	// now activeState too, so RPC ("ENABLED") and the GUI (IsEnabled) can no
	// longer disagree.
	//
	// isPortOpen itself is RETAINED and still serialised, so mncache.dat stays
	// format-compatible with older builds.  It is simply no longer consulted.
	//
	// Validation never read this (verified): pre-activation the weak payee
	// check does not fire; post-activation IsPayeeAValidMasternode and the vote
	// snapshot are chain-derived.  So nodes on either side of this change still
	// accept each other's blocks -- a mixed fleet cannot split over it.
	return activeState == MASTERNODE_ENABLED;
}

// v2.0.0.8 voted-consensus determinism fix.
//
// Returns true iff this masternode's collateral transaction is committed to
// the active chain at a depth of at least VOTER_ELIGIBILITY_DEPTH relative to
// nBlockHeight -- i.e. confirmed at height H such that
//     H + VOTER_ELIGIBILITY_DEPTH <= nBlockHeight.
//
// This is deliberately NOT a function of lastTimeSeen / activeState / ping
// freshness.  Those are wall-clock liveness signals and differ between nodes;
// using them in a consensus denominator is exactly the defect this fix
// removes (see GetCanonicalWinnerFromQueues).  The collateral confirmation height is a
// committed chain fact: every synced node resolves it identically, so
// IsVotingEligible(N) yields the same answer on every node for the same N.
//
// Spentness note: a collateral that is SPENT is correctly handled by the
// ordinary MN-list lifecycle (Check() -> MASTERNODE_VIN_SPENT -> CheckAndRemove
// drops it from vMasternodes), so a spent-collateral MN is simply not present
// to be counted.  This predicate therefore only needs the maturity test; it
// does not perform an "unspent as of N" coin-database query.  The maturity
// test is tip-safe because nBlockHeight is always tip-relative (tip + lookahead)
// in every caller -- the vote system never evaluates deep history.
// v2.0.0.8 Spec B: resolve the collateral confirmation height.
// Pure chain lookup -- identical on every synced node.  Returns -1 if
// the collateral tx is not resolvable on this node (not found, or its
// block is missing from mapBlockIndex).
int CMasternode::GetCollateralConfirmedHeight() const
{
	CTransaction txCollateral;
	uint256 hashBlock = 0;

	if (!GetTransaction(vin.prevout.hash, txCollateral, hashBlock))
	{
		return -1;
	}

	std::map<uint256, CBlockIndex*>::iterator it = mapBlockIndex.find(hashBlock);
	if (it == mapBlockIndex.end() || it->second == NULL)
	{
		return -1;
	}

	return it->second->nHeight;
}

bool CMasternode::IsVotingEligible(int nBlockHeight) const
{
	if (nBlockHeight <= 0)
	{
		return false;
	}

	// Resolve the block height at which the collateral tx was confirmed.
	int nConfirmedHeight = GetCollateralConfirmedHeight();

	if (nConfirmedHeight < 0)
	{
		// Collateral tx not resolvable on this node.  Treat as not
		// eligible rather than guessing -- a node that cannot see the
		// collateral has no business counting this MN toward consensus.
		return false;
	}

	// Maturity + reorg buffer: collateral must be buried at least
	// VOTER_ELIGIBILITY_DEPTH below the height being voted on.
	return (nConfirmedHeight + VOTER_ELIGIBILITY_DEPTH) <= nBlockHeight;
}

int CMasternode::GetMasternodeInputAge()
{
	if(pindexBest == NULL)
	{
		return 0;
	}
	
	if(cacheInputAge == 0)
	{
		cacheInputAge = GetInputAge(vin);
		cacheInputAgeBlock = pindexBest->nHeight;
	}

	return cacheInputAge+(pindexBest->nHeight-cacheInputAgeBlock);
}

std::string CMasternode::Status()
{
	std::string strStatus = "ACTIVE";

	if(activeState == CMasternode::MASTERNODE_ENABLED)
	{
		strStatus = "ENABLED";
	}
	
	if(activeState == CMasternode::MASTERNODE_EXPIRED)
	{
		strStatus = "EXPIRED";
	}
	
	if(activeState == CMasternode::MASTERNODE_VIN_SPENT)
	{
		strStatus = "VIN_SPENT";
	}
	
	if(activeState == CMasternode::MASTERNODE_REMOVE)
	{
		strStatus = "REMOVE";
	}
	
	if(activeState == CMasternode::MASTERNODE_POS_ERROR)
	{
		strStatus = "POS_ERROR";
	}
	
	return strStatus;
}

unsigned int CMasternode::GetSerializeSize(int nType, int nVersion) const
{
	CSerActionGetSerializeSize ser_action;
	unsigned int nSerSize = 0;
	ser_streamplaceholder s;

	s.nType = nType;
	s.nVersion = nVersion;
	
	// serialized format:
	// * version byte (currently 0)
	// * all fields (?)
	{
		LOCK(cs);
		
		unsigned char nVersion = 0;
		READWRITE(nVersion);
		READWRITE(vin);
		READWRITE(addr);
		READWRITE(pubkey);
		READWRITE(pubkey2);
		READWRITE(sig);
		READWRITE(activeState);
		READWRITE(sigTime);
		READWRITE(lastDseep);
		READWRITE(lastTimeSeen);
		READWRITE(cacheInputAge);
		READWRITE(cacheInputAgeBlock);
		READWRITE(unitTest);
		READWRITE(allowFreeTx);
		READWRITE(protocolVersion);
		READWRITE(nLastDsq);
		READWRITE(donationAddress);
		READWRITE(donationPercentage);
		READWRITE(nVote);
		READWRITE(lastVote);
		READWRITE(nScanningErrorCount);
		READWRITE(nLastScanningErrorBlockHeight);
		READWRITE(nLastPaid);
		READWRITE(isPortOpen);
		READWRITE(isOldNode);
	}
	
	return nSerSize;
}

template<typename Stream>
void CMasternode::Serialize(Stream& s, int nType, int nVersion) const
{
	CSerActionSerialize ser_action;
	const bool fGetSize = false;
	const bool fWrite = true;
	const bool fRead = false;
	unsigned int nSerSize = 0;
	assert(fGetSize||fWrite||fRead); /* suppress warning */
	
		// serialized format:
	// * version byte (currently 0)
	// * all fields (?)
	{
		LOCK(cs);
		
		unsigned char nVersion = 0;
		READWRITE(nVersion);
		READWRITE(vin);
		READWRITE(addr);
		READWRITE(pubkey);
		READWRITE(pubkey2);
		READWRITE(sig);
		READWRITE(activeState);
		READWRITE(sigTime);
		READWRITE(lastDseep);
		READWRITE(lastTimeSeen);
		READWRITE(cacheInputAge);
		READWRITE(cacheInputAgeBlock);
		READWRITE(unitTest);
		READWRITE(allowFreeTx);
		READWRITE(protocolVersion);
		READWRITE(nLastDsq);
		READWRITE(donationAddress);
		READWRITE(donationPercentage);
		READWRITE(nVote);
		READWRITE(lastVote);
		READWRITE(nScanningErrorCount);
		READWRITE(nLastScanningErrorBlockHeight);
		READWRITE(nLastPaid);
		READWRITE(isPortOpen);
		READWRITE(isOldNode);
	}
}

template<typename Stream>
void CMasternode::Unserialize(Stream& s, int nType, int nVersion)
{
	CSerActionUnserialize ser_action;
	const bool fGetSize = false;
	const bool fWrite = false;
	const bool fRead = true;
	unsigned int nSerSize = 0;
	assert(fGetSize||fWrite||fRead); /* suppress warning */
	
		// serialized format:
	// * version byte (currently 0)
	// * all fields (?)
	{
		LOCK(cs);
		
		unsigned char nVersion = 0;
		READWRITE(nVersion);
		READWRITE(vin);
		READWRITE(addr);
		READWRITE(pubkey);
		READWRITE(pubkey2);
		READWRITE(sig);
		READWRITE(activeState);
		READWRITE(sigTime);
		READWRITE(lastDseep);
		READWRITE(lastTimeSeen);
		READWRITE(cacheInputAge);
		READWRITE(cacheInputAgeBlock);
		READWRITE(unitTest);
		READWRITE(allowFreeTx);
		READWRITE(protocolVersion);
		READWRITE(nLastDsq);
		READWRITE(donationAddress);
		READWRITE(donationPercentage);
		READWRITE(nVote);
		READWRITE(lastVote);
		READWRITE(nScanningErrorCount);
		READWRITE(nLastScanningErrorBlockHeight);
		READWRITE(nLastPaid);
		READWRITE(isPortOpen);
		READWRITE(isOldNode);
	}
}

template void CMasternode::Serialize<CDataStream>(CDataStream& s, int nType, int nVersion) const;
template void CMasternode::Unserialize<CDataStream>(CDataStream& s, int nType, int nVersion);

