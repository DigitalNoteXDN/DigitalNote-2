#include "compat.h"

#include <boost/lexical_cast.hpp>
#include <boost/filesystem.hpp>
#include <boost/filesystem/fstream.hpp>

#include "net.h"
#include "util.h"
#include "base58.h"
#include "cmasternodeconfigentry.h"

#include "cmasternodeconfig.h"

CMasternodeConfig::CMasternodeConfig()
{
	entries = std::vector<CMasternodeConfigEntry>();
}

std::vector<CMasternodeConfigEntry>& CMasternodeConfig::getEntries()
{
	return entries;
}

void CMasternodeConfig::add(const std::string &alias, const std::string &ip, const std::string &privKey,
		const std::string &txHash, const std::string &outputIndex)
{
	CMasternodeConfigEntry cme(alias, ip, privKey, txHash, outputIndex);

	entries.push_back(cme);
}

// v2.0.0.9 rc12: the alias as shown in the log for a line that is skipped.
// A first token in masternodeprivkey format is shown as "?".
static std::string ConfAliasForLog(const std::string &strAlias)
{
	std::vector<unsigned char> vchData;

	if (DecodeBase58Check(strAlias, vchData) && (vchData.size() == 33 || vchData.size() == 34))
	{
		return "?";
	}

	return strAlias;
}

bool CMasternodeConfig::read(boost::filesystem::path path)
{
	boost::filesystem::ifstream streamConfig(GetMasternodeConfigFile());

	if (!streamConfig.good())
	{
		return true; // No masternode.conf file is OK
	}

	// v2.0.0.9 rc9 (review 3.11 / 2.#19, A18): trim whitespace and a Windows
	// '\r', skip blank lines and '#' comment lines, and skip (with a log line) a
	// malformed line instead of silently dropping it AND every line after it.
	// Returns false if any line was malformed, so init can warn.
	bool fAllParsed = true;
	int nLine = 0;

	for(std::string line; std::getline(streamConfig, line); )
	{
		nLine++;

		const std::string strWhitespace = " \t\r\n";
		const size_t nFirst = line.find_first_not_of(strWhitespace);

		if (nFirst == std::string::npos)
		{
			continue;	// blank (or whitespace-only) line
		}

		line = line.substr(nFirst, line.find_last_not_of(strWhitespace) - nFirst + 1);

		if (line[0] == '#')
		{
			continue;	// comment line
		}

		std::istringstream iss(line);
		std::string alias, ip, privKey, txHash, outputIndex;

		// v2.0.0.9 rc12: log the line number and alias only, never the line.
		if (!(iss >> alias >> ip >> privKey >> txHash >> outputIndex))
		{
			LogPrintf("Could not parse masternode.conf line %d (alias %s), skipping it: fewer than 5 fields\n",
				nLine, ConfAliasForLog(alias).c_str());

			fAllParsed = false;

			continue;
		}

		// v2.0.0.9 rc12: a non-numeric output index is skipped too (the same
		// rule as CActiveMasternode::GetLocalMasternodeVin).
		try
		{
			(void)boost::lexical_cast<int>(outputIndex);
		}
		catch (const boost::bad_lexical_cast&)
		{
			LogPrintf("Could not parse masternode.conf line %d (alias %s), skipping it: output index is not a number\n",
				nLine, ConfAliasForLog(alias).c_str());

			fAllParsed = false;

			continue;
		}

		add(alias, ip, privKey, txHash, outputIndex);
	}

	streamConfig.close();

	return fAllParsed;
}

