#include "compat.h"

#include <boost/random/mersenne_twister.hpp>
#include <boost/random/uniform_int_distribution.hpp>

#include "cchainparams.h"
#include "chainparams.h"
#include "checkpoints.h"
#include "db.h"
#include "init.h"
#include "kernel.h"
#include "net.h"
#include "velocity.h"
#include "masternodeman.h"
#include "cblockindex.h"
#include "main.h"
#include "main_extern.h"
#include "fork.h"
#include "util.h"

#include "blockparams.h"

//////////////////////////////////////////////////////////////////////////////
//
// Standard Global Values
//

//
// Section defines global values for retarget logic
//

double VLF1 = 0;
double VLF2 = 0;
double VLF3 = 0;
double VLF4 = 0;
double VLF5 = 0;
double VLFtmp = 0;
double VRFsm1 = 1;
double VRFdw1 = 0.75;
double VRFdw2 = 0.5;
double VRFup1 = 1.25;
double VRFup2 = 1.5;
double VRFup3 = 2;
double TerminalAverage = 0;
double TerminalFactor = 10000;
double debugTerminalAverage = 0;
CBigNum newBN = 0;
CBigNum oldBN = 0;
int64_t VLrate1 = 0;
int64_t VLrate2 = 0;
int64_t VLrate3 = 0;
int64_t VLrate4 = 0;
int64_t VLrate5 = 0;
int64_t VLRtemp = 0;
int64_t DSrateNRM = BLOCK_SPACING;
int64_t DSrateMAX = BLOCK_SPACING_MAX;
int64_t FRrateDWN = DSrateNRM - 60;
int64_t FRrateFLR = DSrateNRM - 90;
int64_t FRrateCLNG = DSrateMAX + 180;
int64_t difficultyfactor = 0;
int64_t AverageDivisor = 5;
int64_t scanheight = 6;
int64_t scanblocks = 1;
int64_t scantime_1 = 0;
int64_t scantime_2 = 0;
int64_t prevPoW = 0; // hybrid value
int64_t prevPoS = 0; // hybrid value
uint64_t blkTime = 0;
uint64_t cntTime = 0;
uint64_t prvTime = 0;
uint64_t difTime = 0;
uint64_t hourRounds = 0;
uint64_t difCurve = 0;
uint64_t debugHourRounds = 0;
uint64_t debugDifCurve = 0;
bool fDryRun;
bool fCRVreset;
const CBlockIndex* pindexPrev = 0;
const CBlockIndex* BlockVelocityType = 0;
CBigNum bnVelocity = 0;
CBigNum bnOld;
CBigNum bnNew;
std::string difType ("");
unsigned int retarget = DIFF_VRX; // Default with VRX


//////////////////////////////////////////////////////////////////////////////
//
// Debug section
//

//
// Debug log printing
//

void VRXswngdebug()
{
	// Print for debugging
	LogPrintf("Previously discovered %s block: %u: \n",difType.c_str(),prvTime);
	LogPrintf("Current block-time: %u: \n",cntTime);
	LogPrintf("Time since last %s block: %u: \n",difType.c_str(),difTime);

	// Handle updated versions as well as legacy
	if(GetTime() > VERION_1_0_1_5_MANDATORY_UPDATE_START)
	{
		debugHourRounds = hourRounds;
		debugTerminalAverage = TerminalAverage;
		debugDifCurve = difCurve;
		
		while(difTime > (debugHourRounds * 60 * 60))
		{
			debugTerminalAverage /= debugDifCurve;
			
			LogPrintf("diffTime%s is greater than %u Hours: %u \n",difType.c_str(),debugHourRounds,cntTime);
			LogPrintf("Difficulty will be multiplied by: %d \n",debugTerminalAverage);
			
			// Break loop after 5 hours, otherwise time threshold will auto-break loop
			if (debugHourRounds > 5)
			{
				break;
			}
			
			debugDifCurve ++;
			debugHourRounds ++;
		}
	}
	else
	{
		int hours = difTime / 3600;
		
		if(difTime > (hourRounds+0) * 60 * 60)
		{
			LogPrintf("diffTime%s is greater than 1 Hours: %u \n",difType.c_str(),cntTime);
		}
		
		if(difTime > (hourRounds+1) * 60 * 60)
		{
			LogPrintf("diffTime%s is greater than 2 Hours: %u \n",difType.c_str(),cntTime);
		}
		
		if(difTime > (hourRounds+2) * 60 * 60)
		{
			LogPrintf("diffTime%s is greater than 3 Hours: %u \n",difType.c_str(),cntTime);
		}
		
		if(difTime > (hourRounds+3) * 60 * 60)
		{
			LogPrintf("diffTime%s is greater than 4 Hours: %u \n",difType.c_str(),cntTime);
		}
	}

	return;
}

void VRXdebug()
{
	// Print for debugging
	LogPrintf("Terminal-Velocity 1st spacing: %u: \n",VLrate1);
	LogPrintf("Terminal-Velocity 2nd spacing: %u: \n",VLrate2);
	LogPrintf("Terminal-Velocity 3rd spacing: %u: \n",VLrate3);
	LogPrintf("Terminal-Velocity 4th spacing: %u: \n",VLrate4);
	LogPrintf("Terminal-Velocity 5th spacing: %u: \n",VLrate5);
	LogPrintf("Desired normal spacing: %u: \n",DSrateNRM);
	LogPrintf("Desired maximum spacing: %u: \n",DSrateMAX);
	LogPrintf("Terminal-Velocity 1st multiplier set to: %f: \n",VLF1);
	LogPrintf("Terminal-Velocity 2nd multiplier set to: %f: \n",VLF2);
	LogPrintf("Terminal-Velocity 3rd multiplier set to: %f: \n",VLF3);
	LogPrintf("Terminal-Velocity 4th multiplier set to: %f: \n",VLF4);
	LogPrintf("Terminal-Velocity 5th multiplier set to: %f: \n",VLF5);
	LogPrintf("Terminal-Velocity averaged a final multiplier of: %f: \n",TerminalAverage);
	LogPrintf("Prior Terminal-Velocity: %u\n", oldBN);
	LogPrintf("New Terminal-Velocity:  %u\n", newBN);

	return;
}

void GNTdebug()
{
	// Print for debugging
	// Retarget ignoring invalid selection
	if (retarget != DIFF_VRX)
	{
		// debug info for testing
		LogPrintf("GetNextTargetRequired() : Invalid retarget selection, using default \n");
		
		return;
	}

	// Retarget using Terminal-Velocity
	// debug info for testing
	LogPrintf("Terminal-Velocity retarget selected \n");
	LogPrintf("DigitalNote retargetted using: Terminal-Velocity difficulty curve \n");

	return;
}

//////////////////////////////////////////////////////////////////////////////
//
// Difficulty retarget (current section)
//

//
// This is VRX (v3.5) revised implementation
//
// Terminal-Velocity-RateX, v10-Beta-R9, written by Jonathan Dan Zaretsky - cryptocoderz@gmail.com
void VRX_BaseEngine(const CBlockIndex* pindexLast, bool fProofOfStake)
{
	// Set base values
	VLF1 = 0;
	VLF2 = 0;
	VLF3 = 0;
	VLF4 = 0;
	VLF5 = 0;
	VLFtmp = 0;
	TerminalAverage = 0;
	TerminalFactor = 10000;
	VLrate1 = 0;
	VLrate2 = 0;
	VLrate3 = 0;
	VLrate4 = 0;
	VLrate5 = 0;
	VLRtemp = 0;
	difficultyfactor = 0;
	scanblocks = 1;
	scantime_1 = 0;
	scantime_2 = pindexLast->GetBlockTime();
	prevPoW = 0; // hybrid value
	prevPoS = 0; // hybrid value
	// Set prev blocks...
	pindexPrev = pindexLast;

	// ...and deduce spacing
	while(scanblocks < scanheight)
	{
		scantime_1 = scantime_2;
		pindexPrev = pindexPrev->pprev;
		scantime_2 = pindexPrev->GetBlockTime();
		
		// Set standard values
		if(scanblocks > 0)
		{
			if(scanblocks < scanheight-4)
			{
				VLrate1 = (scantime_1 - scantime_2);
				VLRtemp = VLrate1;
			}
			else if(scanblocks < scanheight-3)
			{
				VLrate2 = (scantime_1 - scantime_2);
				VLRtemp = VLrate2;
			}
			else if(scanblocks < scanheight-2)
			{
				VLrate3 = (scantime_1 - scantime_2);
				VLRtemp = VLrate3;
			}
			else if(scanblocks < scanheight-1)
			{
				VLrate4 = (scantime_1 - scantime_2);
				VLRtemp = VLrate4;
			}
			else if(scanblocks < scanheight-0)
			{
				VLrate5 = (scantime_1 - scantime_2);
				VLRtemp = VLrate5;
			}
		}
		
		// Round factoring
		if(VLRtemp >= DSrateNRM)
		{
			VLFtmp = VRFsm1;
			if(VLRtemp > DSrateMAX)
			{
				VLFtmp = VRFdw1;
				
				if(VLRtemp > FRrateCLNG)
				{
					VLFtmp = VRFdw2;
				}
			}
		}
		else if(VLRtemp < DSrateNRM)
		{
			VLFtmp = VRFup1;
			if(VLRtemp < FRrateDWN)
			{
				VLFtmp = VRFup2;
				
				if(VLRtemp < FRrateFLR)
				{
					VLFtmp = VRFup3;
				}
			}
		}
		
		// Record factoring
		if(scanblocks < scanheight-4)
		{
			VLF1 = VLFtmp;
		}
		else if(scanblocks < scanheight-3)
		{
			VLF2 = VLFtmp;
		}
		else if(scanblocks < scanheight-2)
		{
			VLF3 = VLFtmp;
		}
		else if(scanblocks < scanheight-1)
		{
			VLF4 = VLFtmp;
		}
		else if(scanblocks < scanheight-0)
		{
			VLF5 = VLFtmp;
		}
		
		// Log hybrid block type
		//
		// v1.0
		if(pindexBest->GetBlockTime() < 1520198278) // ON Sunday, March 4, 2018 9:17:58 PM
		{
			if(fProofOfStake)
			{
				prevPoS++;
			}
			
			else if(!fProofOfStake)
			{
				prevPoW ++;
			}
		}
		
		// v1.1
		if(pindexBest->GetBlockTime() > 1520198278) // ON Sunday, March 4, 2018 9:17:58 PM
		{
			if(pindexPrev->IsProofOfStake())
			{
				prevPoS ++;
			}
			else if(pindexPrev->IsProofOfWork())
			{
				prevPoW ++;
			}
		}

		// move up per scan round
		scanblocks ++;
	}

	// Final mathematics
	TerminalAverage = (VLF1 + VLF2 + VLF3 + VLF4 + VLF5) / AverageDivisor;

	return;
}

void VRX_Simulate_Retarget()
{
	// Perform retarget simulation
	TerminalFactor *= TerminalAverage;
	difficultyfactor = TerminalFactor;
	bnOld.SetCompact(BlockVelocityType->nBits);
	bnNew = bnOld / difficultyfactor;
	bnNew *= 10000;

	// Reset TerminalFactor for actual retarget
	TerminalFactor = 10000;

	return;
}

void VRX_ThreadCurve(const CBlockIndex* pindexLast, bool fProofOfStake, int64_t nNewBlockTime)
{
	// Run VRX engine
	VRX_BaseEngine(pindexLast, fProofOfStake);

	//
	// Skew for less selected block type
	//

	// Version 1.0
	//
	int64_t nNow = nBestHeight; int64_t nThen = 1493596800; // Toggle skew system fork - Mon, 01 May 2017 00:00:00 GMT

	if(nNow > nThen)
	{
		if(prevPoW < prevPoS && !fProofOfStake)
		{
			if((prevPoS-prevPoW) > 3)
			{
				TerminalAverage /= 3;
			}
		}
		else if(prevPoW > prevPoS && fProofOfStake)
		{
			if((prevPoW-prevPoS) > 3)
			{
				TerminalAverage /= 3;
			}
		}
		
		if(TerminalAverage < 0.5)
		{
			TerminalAverage = 0.5;
		}
	} // limit skew to halving

	// Version 1.1 curve-patch
	//
	if(pindexBest->GetBlockTime() > 1520198278) // ON Sunday, March 4, 2018 9:17:58 PM
	{
		// Define time values
		blkTime = pindexLast->GetBlockTime();

		// v2.0.0.8 PB-1: genesis-boundary guard.
		//
		// BlockVelocityType comes from GetLastBlockIndex(pindexLast,
		// fProofOfStake), which walks back to the most recent block of
		// the requested type.  Its loop terminates either on a type
		// match OR on pprev == NULL -- so on a chain that contains NO
		// block of the requested type, it returns the genesis block.
		//
		// This happens in practice on a PoW-only chain (a fresh
		// testnet): the staker calls GetNextTargetRequired(pindexPrev,
		// fProofOfStake=true) -> VRX_Retarget(.., true) ->
		// GetLastBlockIndex(.., true), which finds no PoS block and
		// returns genesis.  genesis->pprev is NULL, so the original
		// line `BlockVelocityType->pprev->GetBlockTime()` dereferenced
		// NULL and crashed with an access violation reading address
		// 0xF4 (the offset of CBlockIndex::nTime, which GetBlockTime
		// reads).  This is the PB-1 "PoS staking crash" -- latent on
		// mainnet (which always has PoS blocks, so the walk never
		// reaches genesis) and only triggered on PoW-only testnet.
		//
		// When BlockVelocityType has no predecessor of context, there
		// is no prior same-type interval to measure.  We set cntTime
		// and prvTime equal so difTime == 0: the curve-recovery loop
		// below simply does not engage, which is the correct behaviour
		// when there is no history to recover difficulty against.
		if (BlockVelocityType != NULL && BlockVelocityType->pprev != NULL)
		{
			cntTime = BlockVelocityType->GetBlockTime();
			prvTime = BlockVelocityType->pprev->GetBlockTime();
		}
		else if (BlockVelocityType != NULL)
		{
			// genesis (or any block with no pprev): no prior interval.
			cntTime = BlockVelocityType->GetBlockTime();
			prvTime = cntTime;
		}
		else
		{
			// defensive: GetLastBlockIndex returned NULL.  Should not
			// happen while pindexLast is non-NULL, but never deref blind.
			cntTime = blkTime;
			prvTime = blkTime;
		}

		difTime = cntTime - prvTime;
		hourRounds = 1;
		difCurve = 2;
		fCRVreset = false;

		// Debug print toggle
		if(fProofOfStake)
		{
			difType = "PoS";
		}
		else
		{
			difType = "PoW";
		}
		
		// v2.0.0.9 rc12: only under -debug=retarget.  It was "if(fDebug)",
		// true for ANY -debug category, and the staker runs this on every
		// stake attempt, so e.g. debug=masternode grew a staker's debug.log
		// to gigabytes.  The debug* globals it sets are used only inside it.
		if(LogAcceptCategory("retarget"))
		{
			VRXswngdebug();
		}
		
		// Version 1.2 Extended Curve Run Upgrade
		if(pindexLast->GetBlockTime() > VERION_1_0_1_5_MANDATORY_UPDATE_START)
		{// ON Tuesday, Jul 02, 2019 12:00:00 PM PDT
			// v2.0.0.9 rc9 note (review 2 3.#5): the first paragraph below
			// describes the ORIGINAL v2.0.0.8 design.  It was replaced by
			// the RESYNC FIX that follows: the stall term is now measured
			// from the targeted block's own timestamp (nNewBlockTime), NOT
			// the wall clock.  "wallClockDelta" is a historical name.
			//
			// v2.0.0.8 difficulty-recovery: use WALL CLOCK time since the
			// last block, not the block-timestamp delta.  The original
			// logic compared two block timestamps that are identical on
			// PoW retarget (both come from the same `pindexLast` PoW block),
			// so difTime was always 0 and the recovery loop never engaged.
			// This bit when rapid mining drove difficulty up faster than
			// network hashrate could sustain, leaving the chain stalled
			// with no automatic recovery.
			//
			// Now: difTime = max(blkTime - cntTime, wallClock - blkTime).
			// The first term preserves the original behaviour for normal
			// retarget paths.  The second term engages the recovery loop
			// when no blocks have been produced for 1+ hours, dropping
			// difficulty progressively until mining catches up.
			// v2.0.0.8 RESYNC FIX -- the retarget MUST be deterministic.
			//
			// The original line was:
			//     wallClockDelta = GetAdjustedTime() - blkTime;
			// GetAdjustedTime() is the node's WALL CLOCK.  That makes the
			// computed difficulty depend on *when the calculation runs*:
			//   - at mint time, GetAdjustedTime() ~= the new block's
			//     timestamp, so a small delta -- recovery loop usually
			//     does not engage;
			//   - at re-validation during a resync, GetAdjustedTime() is
			//     "now" (possibly weeks later), so the delta is enormous,
			//     the recovery loop engages hard, and VRX computes a
			//     COMPLETELY DIFFERENT nBits than the block carries ->
			//     AcceptBlock() : incorrect proof-of-work -> the node
			//     cannot resync past the first non-dry-run block (130).
			//
			// The fix: measure stall time from the TARGETED block's own
			// timestamp (nNewBlockTime -- the block at pindexLast->nHeight
			// + 1).  That value is fixed chain data: every node, at mint
			// time and forever after, computes the identical delta and
			// therefore the identical nBits.
			//
			// Behaviour is preserved for live operation: at mint time the
			// producer passes the new block's nTime (or, in some mining
			// RPCs, GetAdjustedTime()), which is ~now -- so the
			// stall-recovery curve still engages for a genuinely stalled
			// chain.  Only the non-determinism is removed.
			//
			// nNewBlockTime == 0 means "not supplied" -> fall back to the
			// old wall-clock behaviour.  v2.0.0.9 rc9: no caller passes 0;
			// this is a defensive, NON-DETERMINISTIC fallback only.
			int64_t blockDelta = blkTime - cntTime;
			int64_t nEffectiveNewTime = (nNewBlockTime > 0)
											? nNewBlockTime
											: GetAdjustedTime();
			int64_t wallClockDelta = nEffectiveNewTime - blkTime;
			difTime = std::max(blockDelta, wallClockDelta);
			// Run Curve
			while(difTime > (hourRounds * 60 * 60))
			{
				// Break loop after 5 hours, otherwise time threshold will auto-break loop
				if (hourRounds > 5)
				{
					fCRVreset = true;
					
					break;
				}
				
				// Drop difficulty per round
				TerminalAverage /= difCurve;
				// Simulate retarget for sanity
				VRX_Simulate_Retarget();
				// Increase Curve per round
				difCurve ++;
				// Move up an hour per round
				hourRounds ++;
			}
		}
		else
		{// Version 1.1 Standard Curve Run
			if(difTime > (hourRounds+0) * 60 * 60)
			{
				TerminalAverage /= difCurve;
			}
			
			if(difTime > (hourRounds+1) * 60 * 60)
			{
				TerminalAverage /= difCurve;
			}
			
			if(difTime > (hourRounds+2) * 60 * 60)
			{
				TerminalAverage /= difCurve;
			}
			
			if(difTime > (hourRounds+3) * 60 * 60)
			{
				TerminalAverage /= difCurve;
			}
		}
	}

	return;
}

void VRX_Dry_Run(const CBlockIndex* pindexLast)
{
	// Check for blocks to index | Allowing for initial chain start
	if (pindexLast->nHeight < scanheight+124)
	{
		fDryRun = true;
		
		return; // can't index prevblock
	}

	// Reset difficulty for payments update
	if(pindexLast->GetBlockTime() > 0)
	{
		if(pindexLast->GetBlockTime() > VERION_1_0_1_5_MANDATORY_UPDATE_START) // ON Tuesday, 2 July 2019 19:00:00 GMT
		{
			if(pindexLast->GetBlockTime() < VERION_1_0_1_5_MANDATORY_UPDATE_START + 480)
			{
				fDryRun = true;
				
				return; // diff reset
			}
		}
		
		if(pindexLast->GetBlockTime() > VERION_1_0_1_5_MANDATORY_UPDATE_START) // ON Tuesday, Jul 02, 2019 12:00:00 PM PDT
		{
			if(pindexLast->GetBlockTime() < VERION_1_0_1_5_MANDATORY_UPDATE_START+480)
			{
				fDryRun = true;
				
				return; // diff reset
			}
		}
	}

	// Test Fork
	if (nLiveForkToggle != 0)
	{
		// Do nothing
	}// TODO setup next testing fork

	// Standard, non-Dry Run
	fDryRun = false;

	return;
}

unsigned int VRX_Retarget(const CBlockIndex* pindexLast, bool fProofOfStake, int64_t nNewBlockTime)
{
	// Set base values
	bnVelocity = fProofOfStake ? Params().ProofOfStakeLimit() : Params().ProofOfWorkLimit();

	// Differentiate PoW/PoS prev block
	BlockVelocityType = GetLastBlockIndex(pindexLast, fProofOfStake);

	// Check for a dry run
	VRX_Dry_Run(pindexLast);

	if(fDryRun)
	{
		// v2.0.0.8 DIAGNOSTIC
		LogPrint("retarget", "VRX_Retarget DIAG: height=%d path=DRYRUN nNewBlockTime=%d -> nBits=%08x\n",
				  (pindexLast ? pindexLast->nHeight + 1 : -1), (int64_t)nNewBlockTime,
				  bnVelocity.GetCompact());

		return bnVelocity.GetCompact();
	}

	// Run VRX threadcurve
	VRX_ThreadCurve(pindexLast, fProofOfStake, nNewBlockTime);

	if (fCRVreset)
	{
		// v2.0.0.8 DIAGNOSTIC -- the recovery loop tripped hourRounds>5
		// (or otherwise set fCRVreset) and we are about to return the
		// difficulty FLOOR.  difTime/hourRounds/difCurve show how the
		// recovery loop behaved for this block.
		LogPrint("retarget", "VRX_Retarget DIAG: height=%d path=CRVRESET nNewBlockTime=%d blkTime=%d difTime=%d hourRounds=%d difCurve=%d -> nBits=%08x (FLOOR)\n",
				  (pindexLast ? pindexLast->nHeight + 1 : -1), (int64_t)nNewBlockTime,
				  (int64_t)blkTime, (int64_t)difTime, (int64_t)hourRounds, (int64_t)difCurve,
				  bnVelocity.GetCompact());

		return bnVelocity.GetCompact();
	}

	// Retarget using simulation
	VRX_Simulate_Retarget();

	// Limit
	if (bnNew > bnVelocity)
	{
		bnNew = bnVelocity;
	}

	// Final log
	oldBN = bnOld.GetCompact();
	newBN = bnNew.GetCompact();

	// Debug print toggle (v2.0.0.9 rc12: -debug=retarget only, see VRXswngdebug above)
	if(LogAcceptCategory("retarget"))
	{
		VRXdebug();
	}

	// v2.0.0.8 DIAGNOSTIC -- normal computed path (no dry run, no reset).
	LogPrint("retarget", "VRX_Retarget DIAG: height=%d path=NORMAL nNewBlockTime=%d blkTime=%d difTime=%d hourRounds=%d difCurve=%d oldBN=%08x -> nBits=%08x\n",
			  (pindexLast ? pindexLast->nHeight + 1 : -1), (int64_t)nNewBlockTime,
			  (int64_t)blkTime, (int64_t)difTime, (int64_t)hourRounds, (int64_t)difCurve,
			  oldBN, bnNew.GetCompact());

	// Return difficulty
	return bnNew.GetCompact();
}

//////////////////////////////////////////////////////////////////////////////
//
// Difficulty retarget (function)
//

unsigned int GetNextTargetRequired(const CBlockIndex* pindexLast, bool fProofOfStake, int64_t nNewBlockTime)
{
	// Retarget using Terminal-Velocity
	// debug info for testing (v2.0.0.9 rc12: -debug=retarget only)
	if(LogAcceptCategory("retarget"))
	{
		GNTdebug();
	}

	return VRX_Retarget(pindexLast, fProofOfStake, nNewBlockTime);
}

//////////////////////////////////////////////////////////////////////////////
//
// Coin base subsidy
//
// v2.0.0.9 rc9 NOTE (review 2 3.#2; inherited): the plan below is HISTORICAL
// and does not describe the code.  There is NO supply cap: the "hardCap"
// branches in GetProofOfWorkReward / GetProofOfStakeReward only run at height
// <= 1 (nReservePhaseStart = 1).  Masternode payment is 150 XDN from block
// 403117 (GetMasternodePayment), and the SeeSaw was removed in 1.0.4.2.
// The reward code is CONSENSUS: do not "restore" a cap (that is a hard fork).
//
// Reward calculations for 25-years of XDN emissions
// 10 Billion Total     | 8 Billion Premine
// 100% Remaining XDN   : 2,000,000,000
// ----------------------------------
// Block numbers based on 2-minute blocktime average
// (Not including initial 250 starting blocks)
// Blocks per day       :     720
// Blocks per month     :  21,600
// Blocks per year      : 262,800
// ----------------------------------
// 100% for Calculations: 720 blocks per day
// Payout per block     : 300 XDN
// Payout per day       : 300 * ((1 * 60 * 60) / (2 * 60) * 24)                   =       216,000 XDN
// Payout per month     : 300 * (((1 * 60 * 60) / (2 * 60) * 24) * 30)            =     6,480,000 XDN
// Payout per year      : 300 * (((1 * 60 * 60) / (2 * 60) * 24) * 365)           =    78,840,000 XDN
// Mineout              : 300 * (25.36 * (((1 * 60 * 60) / (2 * 60) * 24) * 365)) = 2,000,000,000 XDN
// ----------------------------------
// (Network Allocation) (BLOCKS | 25-Years of minting)
// Singular Payout      : 150-->50 XDN
// Maternode Payout     : 100-->200 XDN
// DevOps Payout        : 50 XDN
// ----------------------------------
// (PLEASE NOTE)
// Masternode Payout is calculated based on the assumption of starting payout date of Masternode Payout and
// DevOps payout matching in terms of start date. 
// DevOps may or may not start at at the same time as the Masternode Payouts at which point the numbers
// will be skewed off slightly in either direction.
// This is the same for DevOps payout, it is assumed for its calculations that it starts with Masternode
// Payouts.
// ----------------------------------
// (Masternode | Network) SeeSaw
// Increment step       : 20% step
// Interval             : 30 blocks
// Step per Interval    : 1 (20% step per interval)
// Steps per swing      : 5 Steps up or down 
// Epoch (SeeSaw finish): 15 Intervals
// Upswing Duration     : 5 Intervals
// Downswing Duration   : 5 Intervals
// Idle Duration        : 5 Intervals (no adjustment)
//

//
// Masternode Select Payout Toggle
//
/*
bool fMNselect(int nHeight)
{
	// Try to get frist masternode in our list
	CMasternode* winningNode = mnodeman.GetCurrentMasterNode(1);

	// If initial sync or we can't find a masternode in our list
	if(IsInitialBlockDownload() || !winningNode)
	{
		// Return false (for sanity, we have no masternode to pay)
		LogPrintf("MasterNode Select Validation : Either still syncing or no masternodes found\n");
		
		return false;
	}

	// Set TX values
	CScript payee;
	CTxIn vin;

	//spork
	if(masternodePayments.GetWinningMasternode(nHeight, payee, vin))
	{
		LogPrintf("MasterNode Select Validation: SUCCEEDED\n");
		
		return true;
	}

	return false;
}
*/

//
// PoW coin base reward
//
int64_t GetProofOfWorkReward(int nHeight, int64_t nFees)
{
	int64_t nSubsidy = nBlockStandardReward;

	if(nHeight == VERION_1_0_4_2_MANDATORY_UPDATE_BLOCK)
	{
		nSubsidy += 1000000000 * COIN;
	}

	// Testnet: reserve phase ends at TESTNET_RESERVE_PHASE_END_HEIGHT.
	// Blocks beyond that pay standard reward regardless of money supply.
	if(TestNet() && nHeight > TESTNET_RESERVE_PHASE_END_HEIGHT)
	{
		LogPrint("creation", "GetProofOfWorkReward() : create=%s nSubsidy=%d\n", FormatMoney(nSubsidy), nSubsidy);

		return nSubsidy + nFees;
	}

	if(nHeight > nReservePhaseStart)
	{
		if(pindexBest->nMoneySupply < (nBlockRewardReserve * 100))
		{
			nSubsidy = nBlockRewardReserve;
		}
	}
	// "hardCap v2.1" -- NOT a supply cap: this is the else of
	// nHeight > nReservePhaseStart (= 1), so it only runs at height <= 1.
	// Consensus code; keep as is (v2.0.0.9 rc9 note, review 2 3.#2).
	else if(pindexBest->nMoneySupply > MAX_SINGLE_TX)
	{
		LogPrint("MINEOUT", "GetProofOfWorkReward(): create=%s nFees=%d\n", FormatMoney(nFees), nFees);
		
		return nFees;
	}

	LogPrint("creation", "GetProofOfWorkReward() : create=%s nSubsidy=%d\n", FormatMoney(nSubsidy), nSubsidy);

	return nSubsidy + nFees;
}

//
// PoS coin base reward
//
int64_t GetProofOfStakeReward(const CBlockIndex* pindexPrev, int64_t nCoinAge, int64_t nFees)
{
	int64_t nSubsidy = nBlockStandardReward;

	if(pindexPrev->nHeight+1 == VERION_1_0_4_2_MANDATORY_UPDATE_BLOCK)
	{
		nSubsidy += 1000000000 * COIN;
	}

	// Testnet: reserve phase ends at TESTNET_RESERVE_PHASE_END_HEIGHT.
	// Blocks beyond that pay standard reward regardless of money supply.
	if(TestNet() && pindexPrev->nHeight+1 > TESTNET_RESERVE_PHASE_END_HEIGHT)
	{
		LogPrint("creation", "GetProofOfStakeReward(): create=%s nCoinAge=%d\n", FormatMoney(nSubsidy), nCoinAge);

		return nSubsidy + nFees;
	}

	if(pindexPrev->nHeight+1 > nReservePhaseStart)
	{
		if(pindexBest->nMoneySupply < (nBlockRewardReserve * 100))
		{
			nSubsidy = nBlockRewardReserve;
		}
	}
	// "hardCap v2.1" -- NOT a supply cap: this is the else of
	// nHeight > nReservePhaseStart (= 1), so it only runs at height <= 1.
	// Consensus code; keep as is (v2.0.0.9 rc9 note, review 2 3.#2).
	else if(pindexBest->nMoneySupply > MAX_SINGLE_TX)
	{
		LogPrint("MINEOUT", "GetProofOfStakeReward(): create=%s nFees=%d\n", FormatMoney(nFees), nFees);
		
		return nFees;
	}

	LogPrint("creation", "GetProofOfStakeReward(): create=%s nCoinAge=%d\n", FormatMoney(nSubsidy), nCoinAge);

	return nSubsidy + nFees;
}

//
// Masternode coin base reward
//
int64_t GetMasternodePayment(int nHeight, int64_t blockValue)
{
	if(nHeight >= VERION_1_0_4_2_MANDATORY_UPDATE_BLOCK)
	{
		return 150 * COIN;
	}

	return 100 * COIN;
}

//
// DevOps coin base reward
//
int64_t GetDevOpsPayment(int nHeight, int64_t blockValue)
{
	if(nHeight == VERION_1_0_4_2_MANDATORY_UPDATE_BLOCK)
	{
		return 1000000000 * COIN;
	}

	return 50 * COIN; // 50 XDN per block
}

