/*
Myrddin XBoard / WinBoard compatible chess engine written in C
Copyright(C) 2026  John Merlino

This program is free software : you can redistribute it and /or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program. If not, see <https://www.gnu.org/licenses/>.
*/

// Myrddin chess engine written by John Merlino, with lots of inspiration, assistance and patience (and perhaps some code) by:
// Andres Valverde - EveAnn and part of the Dirty team (provided many improvements and speedups)
// Martin Sedlak - Cheng and Myracle GUI (provided very useful advice and a magnificent GUI for testing!)
// David Carteau - Orion and Cerebrum
// Lars Hallerstrom - The Mad Tester!
// Ron Murawski - Horizon (great amounts of assistance as I was starting out, plus hosting Myrddin's site)
// Dann Corbit - Helped bring the first bitboard version of Myrddin to release
// Ed Schröder and Jeroen Noomen - ProDeo Opening Book
// Pradu Kannan - Magicmoves bitboard move generator for sliding pieces
// Bruce Moreland - Gerbil (well-documented code on his website taught me the basics)
// Tom Kerrigan - TSCP (a great starting point)
// Dr. Robert Hyatt - Crafty (helped us all)
// Vladimir Medvedev - Greko (showed how strong a small, simple program could be)
// The Chessmaster Team - Lots of brilliant people, but mostly Johan de Koning (The King engine), Don Laabs, James Stoddard and Dave Cobb
//
// DONE -- add to release notes
// Significant increase in Cerebrum evaluation inference speed (thanks to Andres Valverde!)
// Added UCI support (again, thanks to Andres Valverde) - Myrddin now supports both UCI and Xboard
// New larger net created with over 2B positions - roughly 60% from self-play and 40% from high level Lichess games
// Added countermove heuristic
// Fixed a bug that could cause an illegal move about once every 2000 games (again, many thanks to Andres Valverde - and Claude - for finding it!)
//
// TODO -- in no particular order

#include <conio.h>
#include <signal.h>
#include <direct.h>
#include <sys/timeb.h>
#include <string.h>
#include "myrddin.h"
#include "Bitboards.h"
#include "movegen.h"
#include "think.h"
#include "eval.h"
#include "fen.h"
#include "book.h"
#include "hash.h"
#include "magicmoves.h"
#include "cerebrum 2-0.h"

#if USE_EGTB
#include "tbprobe.h"
#include "gtb-probe.h"
#endif

char	szVersion[16] = "Myrddin 0.97";
char	szInfo[32] = "12/1/26";

CHESSMOVE	cmGameMoveList[MAX_MOVE_LIST];

// initialization file settings
BOOL 			bLog=FALSE;
BOOL			bKibitz=FALSE;
BOOL			bSlave=FALSE;
int				nCPUs = 1;

#if USE_EGTB
int				nEGTBCompressionType=tb_CP4;
char			szEGTBPath[MAX_PATH];
BOOL			bNoTB = FALSE;
#else
BOOL			bNoTB = TRUE;
#endif

// other (evil) globals
unsigned int	nGameMove;
int				nDepth, nThinkDepth, nPrevPVEval;
int				nCompSide;
unsigned int	nThinkTime, nPonderTime, nFischerInc, nLevelMoves, nMovesBeforeControl;
int				nClockRemaining;	// needs to be signed because it can be temporarily negative when calculating time to think
unsigned int	nCheckNodes, nThinkNodes;
CHESSMOVE		cmChosenMove, cmPonderMove;
BB_BOARD		bbPonderRestore;
ULONGLONG		nThinkStart;
BOOL 			bPost, bStoreCommand, bInBook, bPondering, bXboard, bComputer, bExactThinkTime, bExactThinkDepth, bExactThinkNodes;
BOOL			bUCI = FALSE;
int				nResignVal = 0, nResignMoves = 0;
int				nEngineMode, nEngineCommand;
PosSignature	dwInitialPosSignature;
FILE		   *logfile;
char			line[16384], command[512];	// line is large enough for a UCI "position ... moves" command
int				is_pipe = 0;
HANDLE			input_handle = 0;
int				nSlaveNum = -1;

#if USE_SMP
char			szProgName[MAX_PATH];
char			szSharedMemName[128], szSharedHashName[128];
HANDLE			hSharedMem = NULL;
HANDLE			hSharedHash = NULL;
SHARED_HASH		*shSharedHash;
SHARED_MEM		*smSharedMem;
STARTUPINFO		si;
PROCESS_INFORMATION	pi[MAX_CPUS];
#endif

const PieceType	BackRank[BSIZE] = {ROOK, KNIGHT, BISHOP, QUEEN, KING, BISHOP, KNIGHT, ROOK};

#if USE_SMP
/*========================================================================
** SendSlavesString -- Sends (forwards) a command string to all slave 
** processes
**========================================================================
*/
void SendSlavesString(char *szString)
{
	int	x;
	char *c;

	if (nCPUs <= 1)
		return;

	if (!smSharedMem)
		return;

	// strip trailing carriage return if there is one
    c = (char *)strrchr(szString, '\n');
    if (c)
        *c = '\0';

#if DEBUG_SMP
	fprintf(logfile, "Sending slaves -- %s\n", szString);
#endif

	for (x = 0; x < nCPUs - 1; x++)
	{
		if (smSharedMem->sdSlaveData[x].bLocked || (strlen(smSharedMem->sdSlaveData[x].szEngineCommand[smSharedMem->sdSlaveData[x].nNextToSend])))
			Sleep(10);

		smSharedMem->sdSlaveData[x].bLocked = TRUE;
		strcpy(smSharedMem->sdSlaveData[x].szEngineCommand[smSharedMem->sdSlaveData[x].nNextToSend], szString);
		smSharedMem->sdSlaveData[x].nNextToSend = (smSharedMem->sdSlaveData[x].nNextToSend + 1) % NUM_SLAVE_STRINGS;
		smSharedMem->sdSlaveData[x].bLocked = FALSE;
	}
}

/*========================================================================
** ZeroSlaveNodes -- Clears the number of nodes searched by each process
**========================================================================
*/
void ZeroSlaveNodes(void)
{
	int x;

	if (nCPUs <= 1)
		return;

	if (!smSharedMem)
		return;

	for (x = 0; x < nCPUs - 1; x++)
		smSharedMem->sdSlaveData[x].nSearchNodes = 0;
}
#endif

/*========================================================================
** SetHashSize - set the hash size based on ini file setting or GUI command
**========================================================================
*/
void SetHashSize(unsigned int size)	// size in MB
{
	if (size == 0)
		size = 2;

	// Shift highest bit down
	unsigned int p = 1U << (sizeof(size) * CHAR_BIT - 1);
	while (p > size)
		p >>= 1;

	// this distribution of the memory allocation will result in about 15% more memory than requested - no big deal
	dwHashSize = p << 15;	// number of entries in transposition table
	dwEvalHashSize = dwHashSize;	// number of entries in eval table
//	printf("size = %d, dwHashSize = %08X, %ld, dwEvalHashSize = %08X, %ld\n", size, dwHashSize, dwHashSize * sizeof(HASH_ENTRY), dwEvalHashSize, dwEvalHashSize * sizeof(EVAL_HASH_ENTRY));
}

/*========================================================================
** ParseIniFile -- Handle commands from the initialization file
**========================================================================
*/
void ParseIniFile(void)
{
    FILE   *IniFile;
    char	command[256];

    IniFile = fopen("Myrddin.ini", "rt");
    if (!IniFile)
    {
        printf("Myrddin.ini initialization file not found!\n");
        return;
    }

    while (fgets(command, 256, IniFile))
    {
        if (*command == 0)
            break;

        if (strnicmp(command, "logfile=", 8) == 0)
        {
            // "logfile" -- valid values: 1 = create logfile, 0 = do not create logfile
            bLog = (command[8] == '1');
        }
        else if (strnicmp(command, "kibitz=", 7) == 0)
        {
            // "kibitz" -- valid values: 1 = kibitz PV output, 0 = do not kibitz PV output
            bKibitz = (command[7] == '1');
        }
		else if (strnicmp(command, "resign=", 7) == 0)
		{
			// "resign" -- valid values: 1 = allow resigning, 0 = do not allow resigning
			nResignVal = atoi(&command[7]);
		}
#if USE_HASH
        else if (strnicmp(command, "hashsize=", 9) == 0)
        {
            int	v;

            // "hashsize" -- valid values: any number between 0 and 2048, specifying requested size in MB
            // preferably a power of 2, will round DOWN if not
            v = atoi(&command[9]);
			if (!bSlave)	// slaves get the hash size from the master's commandline
				SetHashSize(v);
        }
#endif
#if USE_EGTB
        else if (strnicmp(command, "egtbcompressiontype=", 20) == 0)
        {
            // "egtbcompressiontype" -- valid values: 0 = uncompressed, 1-4 = compression types 1-4 (4 is default and recommended)
            nEGTBCompressionType = atoi(&command[20]);
        }
        else if (strnicmp(command, "egtbfolder=", 10) == 0)
        {
            char *c;

            // "egtbfolder" -- valid values: valid folder location for EGTB files
            strcpy(szEGTBPath, command+11);

            // strip off trailing carriage return
            c = strrchr(szEGTBPath, '\n');
            if (c)
                *c = '\0';

            // strip off spaces
            c = strchr(szEGTBPath, ' ');
            if (c)
                *c = '\0';
        }
#endif
#if USE_SMP
        else if (strnicmp(command, "cpus=", 5) == 0)
		{
            // "cpus" -- number of cpus to use
            nCPUs = atoi(&command[5]);
			nCPUs = max(nCPUs, 1);
			nCPUs = min(nCPUs, MAX_CPUS);
#if DEBUG_SMP
			printf("Number of CPUS = %d\n", nCPUs);
#endif
		}
#endif
    }

    fclose(IniFile);
}

#if USE_SMP
/*========================================================================
** ParseCommandline -- Handle commands from the command line
**========================================================================
*/
void ParseCommandline(int argc, char *argv[])
{
    int		n = 1;
	char	command[64]={0};

    while (n < argc)
    {
        strcpy(command, argv[n]);

#if DEBUG_SMP
		printf("command %d is %s\n", n, command);
#endif

		if (strncmp(command, "sharedmem=", 10) == 0)
		{
			// "sharedmem" -- string containing name of shared memory for slave process game management
			if (bSlave)	// only do this if "slave" has been sent on the commandline first
				strcpy(szSharedMemName, command+10);
		}
		else if (strncmp(command, "sharedhash=", 11) == 0)
		{
			// "sharedhash" -- string containing name of shared memory for slave process transposition/eval/pawn hash 
			if (bSlave)	// only do this if "slave" has been sent on the commandline first
				strcpy(szSharedHashName, command+11);
		}
		else if (strncmp(command, "slave", 5) == 0)
		{
			// "slave" -- this is a slave process for SMP
			bSlave = TRUE;
		}
		else if (strncmp(command, "numslave=", 9) == 0)
		{
			// "numslave" -- this is the slave process number
			if (bSlave)	// only do this if "slave" has been sent on the commandline first
				nSlaveNum = atoi(&command[9]);
		}
		else if (strncmp(command, "hashsize=", 9) == 0)
		{
			// "hashsize" -- the slave must map the same hash size as the master, which may have been changed by the GUI
			if (bSlave)	// only do this if "slave" has been sent on the commandline first
				SetHashSize(atoi(&command[9]));
		}

        n++;
    }
}
#endif

/*========================================================================
** InitializeInput -- Open the stdin pipe for reading
**========================================================================
*/
void InitializeInput(void)
{
    DWORD	dw;

    input_handle = GetStdHandle(STD_INPUT_HANDLE);
    is_pipe = !GetConsoleMode(input_handle, &dw);

    if (!is_pipe)
    {
        SetConsoleMode(input_handle, dw & ~(ENABLE_MOUSE_INPUT | ENABLE_WINDOW_INPUT));
        FlushConsoleInputBuffer(input_handle);
    }

    setvbuf(stdin, (char*)NULL, _IONBF, 0);
    setvbuf(stdout, (char*)NULL, _IONBF, 0);

    signal(SIGINT, SIG_IGN);
}

/*========================================================================
** IsInputAvailable -- Check the stdin pipe for input
**========================================================================
*/
int IsInputAvailable(void)
{
    DWORD	nchars;

    if (is_pipe)
    {
        if (!PeekNamedPipe(input_handle, NULL, 0, NULL, &nchars, NULL))
            exit(-1);

        return (nchars);
    }
    else
        return(_kbhit());
}

/*========================================================================
** PromptForInput - Notify console window that input can now be given by
** the user
**========================================================================
*/
void PromptForInput(void)
{
    if (bSlave || bXboard)
        return;

    printf("> ");
    fflush(stdout);
}

/*========================================================================
** CheckForInput - Check for user input
**========================================================================
*/
BOOL	CheckForInput(BOOL bWaitForInput)
{
#if USE_SMP
	if (bSlave)
	{
		if (bWaitForInput)
		{
			while (strlen(smSharedMem->sdSlaveData[nSlaveNum].szEngineCommand[smSharedMem->sdSlaveData[nSlaveNum].nNextToReceive]) == 0 || smSharedMem->sdSlaveData[nSlaveNum].bLocked)
				Sleep(10);
		}

		if (strlen(smSharedMem->sdSlaveData[nSlaveNum].szEngineCommand[smSharedMem->sdSlaveData[nSlaveNum].nNextToReceive]) && !smSharedMem->sdSlaveData[nSlaveNum].bLocked)
		{
			smSharedMem->sdSlaveData[nSlaveNum].bLocked = TRUE;
#if DEBUG_SMP
			printf("slave %d has some input in slot %d -- '%s'\n", nSlaveNum, smSharedMem->sdSlaveData[nSlaveNum].nNextToReceive, 
				smSharedMem->sdSlaveData[nSlaveNum].szEngineCommand[smSharedMem->sdSlaveData[nSlaveNum].nNextToReceive]);
			fprintf(logfile, "slave %d has some input in slot %d -- '%s'\n", nSlaveNum, smSharedMem->sdSlaveData[nSlaveNum].nNextToReceive,
				smSharedMem->sdSlaveData[nSlaveNum].szEngineCommand[smSharedMem->sdSlaveData[nSlaveNum].nNextToReceive]);
#endif
			strcpy(line, smSharedMem->sdSlaveData[nSlaveNum].szEngineCommand[smSharedMem->sdSlaveData[nSlaveNum].nNextToReceive]);
			char *c = strchr(smSharedMem->sdSlaveData[nSlaveNum].szEngineCommand[smSharedMem->sdSlaveData[nSlaveNum].nNextToReceive], ' ');
			if (c)
				*c = '\0';
			strcpy(command, smSharedMem->sdSlaveData[nSlaveNum].szEngineCommand[smSharedMem->sdSlaveData[nSlaveNum].nNextToReceive]);
			smSharedMem->sdSlaveData[nSlaveNum].szEngineCommand[smSharedMem->sdSlaveData[nSlaveNum].nNextToReceive][0] = '\0';
			smSharedMem->sdSlaveData[nSlaveNum].nNextToReceive = (smSharedMem->sdSlaveData[nSlaveNum].nNextToReceive + 1) % NUM_SLAVE_STRINGS;
			smSharedMem->sdSlaveData[nSlaveNum].bLocked = FALSE;
#if DEBUG_SMP
			printf("command = %s\n", command);
			printf("line = %s\n", line);
#endif
			return(TRUE);
		}
		else
			return(FALSE);
	}
#endif

    if (bWaitForInput == FALSE)
    {
        if (!IsInputAvailable())
            return(FALSE);
    }

    if (!fgets(line, sizeof(line), stdin))
        return(-1);	// shouldn't ever happen

    if (line[0] == '\n')
        return(FALSE);

    if (bLog)
        fprintf(logfile, "> Received %s", line);

    sscanf(line, "%s", command);

    return(TRUE);
}

/*========================================================================
** MoveToString -- converts a CHESSMOVE to a coordinate notation string
**========================================================================
*/
char *MoveToString(char *moveString, CHESSMOVE *move, BOOL bAddMove)
{
    sprintf(moveString, "%s%c%c%c%c", (bAddMove ? "move " : ""),
            BBSQ2COLNAME(move->fsquare), BBSQ2ROWNAME(move->fsquare),
            BBSQ2COLNAME(move->tsquare), BBSQ2ROWNAME(move->tsquare));

    if (move->moveflag & MOVE_PROMOTED)
    {
        int promotedPiece = move->moveflag & MOVE_PIECEMASK;

        switch (promotedPiece)
        {
			case QUEEN:
				strcat(moveString, "Q");
				break;
			case ROOK:
				strcat(moveString, "R");
				break;
			case BISHOP:
				strcat(moveString, "B");
				break;
			case KNIGHT:
				strcat(moveString, "N");
				break;
        }
    }

    return(moveString);
}

char* PVMoveToString(char* moveString, PVMOVE* move, BOOL bAddMove)
{
	sprintf(moveString, "%s%c%c%c%c", (bAddMove ? "move " : ""),
		BBSQ2COLNAME(move->fsquare), BBSQ2ROWNAME(move->fsquare),
		BBSQ2COLNAME(move->tsquare), BBSQ2ROWNAME(move->tsquare));

	if (move->moveflag & MOVE_PROMOTED)
	{
		int promotedPiece = move->moveflag & MOVE_PIECEMASK;

		switch (promotedPiece)
		{
		case QUEEN:
			strcat(moveString, "Q");
			break;
		case ROOK:
			strcat(moveString, "R");
			break;
		case BISHOP:
			strcat(moveString, "B");
			break;
		case KNIGHT:
			strcat(moveString, "N");
			break;
		}
	}

	return(moveString);
}

/*========================================================================
** bbNewGame -- Resets the game board to a new game in the initial position
**========================================================================
*/
void bbNewGame(BB_BOARD *bbBoard)
{
    int x;

#if USE_HASH
//	nHashAge = 0;
	if (!bUCI)	// UCI sends the position before every move, so the hash is only cleared on "ucinewgame"
	    ClearHash();
#endif

#if USE_HISTORY
    ClearHistory();
#endif

#if USE_KILLERS
    ClearKillers(FALSE);
#endif

    ZeroMemory(bbBoard, sizeof(BB_BOARD));

    bbBoard->bbPieces[KING][WHITE] = Bit[BB_E1];
    bbBoard->bbPieces[KING][BLACK] = Bit[BB_E8];

    bbBoard->bbPieces[QUEEN][WHITE] = Bit[BB_D1];
    bbBoard->bbPieces[QUEEN][BLACK] = Bit[BB_D8];

    bbBoard->bbPieces[ROOK][WHITE] = Bit[BB_A1] | Bit[BB_H1];
    bbBoard->bbPieces[ROOK][BLACK] = Bit[BB_A8] | Bit[BB_H8];

    bbBoard->bbPieces[BISHOP][WHITE] = Bit[BB_C1] | Bit[BB_F1];
    bbBoard->bbPieces[BISHOP][BLACK] = Bit[BB_C8] | Bit[BB_F8];

    bbBoard->bbPieces[KNIGHT][WHITE] = Bit[BB_B1] | Bit[BB_G1];
    bbBoard->bbPieces[KNIGHT][BLACK] = Bit[BB_B8] | Bit[BB_G8];

    bbBoard->bbPieces[PAWN][WHITE] = BB_RANK_2;
    bbBoard->bbPieces[PAWN][BLACK] = BB_RANK_7;

    bbBoard->bbMaterial[WHITE] = BB_RANK_1 | BB_RANK_2;
    bbBoard->bbMaterial[BLACK] = BB_RANK_7 | BB_RANK_8;

    bbBoard->bbOccupancy = BB_RANK_1 | BB_RANK_2 | BB_RANK_7 | BB_RANK_8;

    ZeroMemory(&bbBoard->squares, sizeof(bbBoard->squares));
    for (x = 0; x < 8; x++)
    {
        bbBoard->squares[x] = XBLACK|BackRank[x];
        bbBoard->squares[x + 8] = BLACK_PAWN;
        bbBoard->squares[x + 48] = WHITE_PAWN;
        bbBoard->squares[x + 56] = XWHITE|BackRank[x];
    }

    bbBoard->sidetomove = WHITE;

    bbBoard->castles = WHITE_KINGSIDE_BIT | WHITE_QUEENSIDE_BIT | BLACK_KINGSIDE_BIT | BLACK_QUEENSIDE_BIT;
    bbBoard->epSquare = NO_SQUARE;
    bbBoard->fifty = 0;
    bbBoard->inCheck = FALSE;
    bbBoard->signature = GetBBSignature(bbBoard);

	nn_update_all_pieces(bbBoard->Accumulator, bbBoard->bbPieces);

    ZeroMemory(cmGameMoveList, sizeof(cmGameMoveList));
    nGameMove = 0;

#if USE_OPENING_BOOK
    bInBook = TRUE;
#else
	bInBook = FALSE;
#endif
    bComputer = FALSE;

    if (bKibitz)
        printf("tellics kibitz Hello, this is Myrddin, a fledgling chess engine that plays around 3300 ELO. Thanks for playing!\n");
}

/*========================================================================
** GamePositionRepeated - Checks to see if the position on the game board
** has ever occurred in the game
**========================================================================
*/
BOOL GamePositionRepeated(PosSignature dwSignature)
{
    int	n, nReps;

    nReps = 0;

    for (n = nGameMove-2; n >= 0; n--)
    {
        if (cmGameMoveList[n].dwSignature == dwSignature)
        {
            nReps++;
            if (nReps >= 2)
                return(TRUE);
        }

        if (cmGameMoveList[n].dwSignature == 0)	// bail if we find a null move, is this correct?
            return(FALSE);
    }

    return(FALSE);
}

/*========================================================================
** BoardIsMaterialDraw - Checks to see if the material on the game board
** is insufficient for either side to checkmate
**========================================================================
*/
BOOL BoardIsMaterialDraw(BB_BOARD *board)
{
    if (board->bbPieces[QUEEN][WHITE] || board->bbPieces[QUEEN][BLACK]
            || board->bbPieces[ROOK][WHITE] || board->bbPieces[ROOK][BLACK]
            || board->bbPieces[PAWN][WHITE] || board->bbPieces[PAWN][BLACK])
        return(FALSE);

    if (BitCount(board->bbPieces[BISHOP][WHITE] | board->bbPieces[BISHOP][BLACK]
                 | board->bbPieces[KNIGHT][WHITE] | board->bbPieces[KNIGHT][BLACK]) == 1)
        return(TRUE);	// either kings only or just one minor left

    return(FALSE);
}

/*========================================================================
** NotHandled - generic error message when a command can't be handled
** because the engine is thinking
**========================================================================
*/
void	NotHandled(void)
{
    if (bLog)
        fprintf(logfile, "%s command not handled while engine is %s\n", command,
                (nEngineMode == ENGINE_ANALYZING ? "analyzing" : "thinking"));

    printf("%s command not handled while engine is %s\n", command,
           (nEngineMode == ENGINE_ANALYZING ? "analyzing" : "thinking"));
}

/*========================================================================
** UCIBestMove - send the chosen move (and the expected reply) to a UCI GUI
**========================================================================
*/
void UCIBestMove(char *moveString, BOOL bPonderMove)
{
	char	ponderString[8];

	printf("bestmove %s", strlwr(moveString));
	if (bPonderMove && (evalPV.pvLength > 1))
		printf(" ponder %s", strlwr(PVMoveToString(ponderString, &evalPV.pv[1], FALSE)));
	printf("\n");
}

/*========================================================================
** HandleUCICommand - handle UCI commands, returns FALSE if the command
** should still be handled by HandleCommand
**========================================================================
*/
BOOL	HandleUCICommand(void)
{
	char	*c;

	if (!strcmp(command, "isready"))
	{
		printf("readyok\n");
		return(TRUE);
	}

	if (!strcmp(command, "ucinewgame"))
	{
#if USE_HASH
		ClearHash();
#endif
		return(TRUE);
	}

	if (!strcmp(command, "setoption"))
	{
		char	szName[64] = {0};
		int		nValue = 0;

		// translate the options into the equivalent xboard commands
		sscanf(line, "setoption name %63s", szName);
		c = strstr(line, " value ");
		if (c)
			nValue = atoi(c + 7);

		if (!stricmp(szName, "Hash"))
		{
			sprintf(line, "memory %d", nValue);
			strcpy(command, "memory");
			HandleCommand();
#if USE_SMP
			nValue = nCPUs;	// the slaves must be restarted to attach to the new hash
#endif
		}

		if (!stricmp(szName, "Hash") || !stricmp(szName, "Threads"))
		{
#if USE_SMP
			sprintf(line, "cores %d", nValue);
			strcpy(command, "cores");
			HandleCommand();
#endif
		}

		return(TRUE);	// "Ponder" needs nothing, the GUI controls pondering
	}

	if (!strcmp(command, "position"))
	{
		static char	szLine[sizeof(line)];
		char		szFEN[256] = "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1";
		char		*moves;
		int			n;

		strcpy(szLine, line);
		moves = strstr(szLine, " moves ");
		if (moves)
		{
			*moves = '\0';
			moves += 7;
		}

		c = strstr(szLine, "fen ");
		if (c)
		{
			strncpy(szFEN, c + 4, sizeof(szFEN) - 1);
			c = strrchr(szFEN, '\n');
			if (c)
				*c = '\0';
		}

		// set up the board with the existing setboard command
		sprintf(line, "setboard %s", szFEN);
		strcpy(command, "setboard");
		HandleCommand();

		while (moves && (sscanf(moves, "%s%n", command, &n) == 1))
		{
			CHESSMOVE	cmTempMoveList[MAX_LEGAL_MOVES];
			char		moveString[8];
			WORD		nNumMoves;
			int			x;

			moves += n;
			BBGenerateAllMoves(&bbBoard, cmTempMoveList, &nNumMoves, FALSE);
			for (x = 0; x < nNumMoves; x++)
			{
				MoveToString(moveString, &cmTempMoveList[x], FALSE);
				if (!stricmp(moveString, command))
				{
					BBMakeMove(&cmTempMoveList[x], &bbBoard, TRUE);
					cmTempMoveList[x].dwSignature = bbBoard.signature;
					cmGameMoveList[nGameMove++] = cmTempMoveList[x];
					break;
				}
			}
		}

#if USE_SMP
		// send the slaves the final position at once, as they can't buffer the whole move list
		if (nGameMove)
		{
			sprintf(line, "setboard %s", BBBoardToForsythe(&bbBoard, 0, szFEN));
			SendSlavesString(line);
		}
#endif
		nCompSide = NO_SIDE;
		return(TRUE);
	}

	if (!strcmp(command, "go"))
	{
		int	nTime = -1, nInc = 0, nMovesToGo = 0, nMoveTime = 0, nDivisor;

		if (nEngineMode != ENGINE_IDLE)
			return(TRUE);

		bExactThinkTime = bExactThinkDepth = bExactThinkNodes = FALSE;
		nFischerInc = 0;
		nCheckNodes = 0x7FFF;

		if ((c = strstr(line, (bbBoard.sidetomove == WHITE) ? "wtime " : "btime ")))
			nTime = atoi(c + 6);
		if ((c = strstr(line, (bbBoard.sidetomove == WHITE) ? "winc " : "binc ")))
			nInc = atoi(c + 5);
		if ((c = strstr(line, "movestogo ")))
			nMovesToGo = atoi(c + 10);
		if ((c = strstr(line, "movetime ")))
			nMoveTime = atoi(c + 9);

		if ((c = strstr(line, "depth ")))
		{
			nThinkDepth = atoi(c + 6);
			bExactThinkDepth = TRUE;
		}
		else if ((c = strstr(line, "nodes ")))
		{
			nThinkNodes = atoi(c + 6);
			bExactThinkNodes = TRUE;
			nCheckNodes = 0x3FF;
		}
		else if (nMoveTime > 0)
		{
			nThinkTime = nMoveTime;
			nClockRemaining = nMoveTime * 2;	// the search never uses more than half of the clock
		}
		else if (nTime >= 0)
		{
			// same time management as the xboard "level" and "time" commands
			nDivisor = CLOCK_TO_USE;
			nClockRemaining = max(nTime - TIME_BANK, 0);
			if (nClockRemaining <= PANIC_THRESHHOLD)
				nDivisor = PANIC_CLOCK_TO_USE;
			nFischerInc = nInc * 9 / 10;

			if (nFischerInc > 0)
				nThinkTime = (nClockRemaining / nDivisor) + nFischerInc;
			else if (nMovesToGo > 0)
				nThinkTime = nClockRemaining / nMovesToGo;
			else
				nThinkTime = (nClockRemaining / nDivisor);

			if (nThinkTime / 1000 >= 60)
				nCheckNodes = 0xFFFF;
			else if (nThinkTime / 1000 >= 2)
				nCheckNodes = 0x7FFF;
			else
				nCheckNodes = 0x3FFF;
		}
		else
			nEngineCommand = PONDER;	// "go infinite" -- search until "stop"

		if (strstr(line, " ponder") || strstr(line, "infinite"))
			nEngineCommand = PONDER;	// search like pondering until "ponderhit" or "stop"

		nCompSide = bbBoard.sidetomove;
		return(TRUE);
	}

	if (!strcmp(command, "ponderhit") || !strcmp(command, "stop"))
	{
		if (nEngineMode == ENGINE_PONDERING)
		{
			nPonderTime = (unsigned int)(GetTickCount64() - nThinkStart);
			nEngineMode = ENGINE_THINKING;
		}

		if (!strcmp(command, "stop") && (nEngineMode == ENGINE_THINKING))
			nEngineCommand = END_THINKING;	// move now

		return(TRUE);
	}

	return(FALSE);
}

/*========================================================================
** HandleCommand - parse and handle input commands
**========================================================================
*/
void	HandleCommand(void)
{
	if (strlen(command) == 0)
		return;

    if (bLog)
		fprintf(logfile, "Handling Command %s\n", command);

	if (!strcmp(command, "uci"))
	{
		bUCI = bXboard = TRUE;
		printf("\nid name %s\n", szVersion);	// newline ends the "> " prompt printed at startup
		printf("id author John Merlino\n");
#if USE_HASH
		printf("option name Hash type spin default %d min 1 max 4096\n", (int)(dwHashSize >> 15));
#endif
#if USE_SMP
		printf("option name Threads type spin default %d min 1 max %d\n", nCPUs, MAX_CPUS);
#endif
		printf("option name Ponder type check default false\n");
		printf("uciok\n");
		fflush(stdout);
		return;
	}

	if (bUCI && HandleUCICommand())
		return;

    if (!strcmp(command, "protover"))
    {
        int	version;

        sscanf(line, "%s %d", command, &version);
        if (version == 2)
        {
            printf("feature done=0\n");
            printf("feature setboard=1 playother=1 draw=0\n");
            printf("feature sigint=0 sigterm=0 reuse=1 analyze=1 memory=1 nps=1\n");
#if USE_SMP
			printf("feature smp=1\n");
#endif
			printf("feature variants=normal\n");
			printf("feature myname=\"%s\"\n", szVersion);
			printf("feature done=1\n");
            fflush(stdout);
        }

        if (bLog)
            fprintf(logfile, "< Finished protover\n");

        PromptForInput();

        return;
    }

    if (!strcmp(command, "xboard"))
    {
        bXboard = TRUE;
        return;
    }

#if USE_HASH
	if (!strcmp(command, "memory"))
	{
		int size;

		if (nEngineMode == ENGINE_THINKING || nEngineMode == ENGINE_ANALYZING || nEngineMode == ENGINE_PONDERING)
		{
			NotHandled();
			PromptForInput();
			return;
		}

		// adjust the memory size as requested by the GUI
		CloseHash();
		sscanf(line, "%s %d", command, &size);
		SetHashSize(size);
		InitHash();

		PromptForInput();

		return;
	}
#endif

	if (!strcmp(command, "new"))
    {
#if USE_SMP
		if (!bSlave)
			SendSlavesString(command);
#endif

        if ((bStoreCommand == FALSE) &&
                ((nEngineMode == ENGINE_THINKING) || (nEngineMode == ENGINE_ANALYZING) || (nEngineMode == ENGINE_PONDERING)))
        {
            nEngineCommand = STOP_THINKING;
            bStoreCommand = TRUE;
            return;
        }

        bbNewGame(&bbBoard);

        nFischerInc = 0;	// reset the fischer increment

        nCompSide = BLACK;
        if (nEngineMode != ENGINE_ANALYZING)
            PromptForInput();

        if (bLog)
            fprintf(logfile, "< Finished new\n");

        bStoreCommand = FALSE;
        return;
    }

    if (!strcmp(command, "setboard") || !strcmp(command, "loadfen"))
    {
        char   *c;

#if USE_SMP
		if (!bSlave)
			SendSlavesString(line);
#endif

        if ((bStoreCommand == FALSE) &&
                ((nEngineMode == ENGINE_THINKING) || (nEngineMode == ENGINE_ANALYZING) || (nEngineMode == ENGINE_PONDERING)))
        {
            nEngineCommand = STOP_THINKING;
            bStoreCommand = TRUE;
            return;
        }

        if (strlen(line) <= 10)
        {
            printf("Invalid command: %s\n", command);
            PromptForInput();
            return;
        }

        // strip trailing carriage return if there is one
        c = strrchr(line, '\n');
        if (c)
            *c = '\0';

        bbNewGame(&bbBoard);
        if (BBForsytheToBoard(line + 9, &bbBoard) == -1)
		{
			printf("Error parsing FEN %s\nstarting new game\n", line + 9);
			bbNewGame(&bbBoard);
			PromptForInput();
			return;
		}
        bbBoard.inCheck = BBKingInDanger(&bbBoard, bbBoard.sidetomove);
        dwInitialPosSignature = bbBoard.signature = GetBBSignature(&bbBoard);

		nn_update_all_pieces(bbBoard.Accumulator, bbBoard.bbPieces);

#if 0
        WORD	x = 0;
        char	buf[128];
        CHESSMOVE	cmEvalMoveList[MAX_LEGAL_MOVES];

        BBGenerateAllMoves(&bbBoard, &cmEvalMoveList[0], &x, FALSE);
        printf("%d moves from position %s\n", x, BBBoardToForsythe(&bbBoard, 0, buf));
#endif

        nCompSide = NO_SIDE;
        if (nEngineMode != ENGINE_ANALYZING)
			PromptForInput();

        if (bLog)
			fprintf(logfile, "< Finished setboard\n");

        bStoreCommand = FALSE;
        return;
    }

#if USE_SMP
    if (!strncmp(command, "cores", 5))
	{
		if (bSlave)
			return;

        if (nEngineMode == ENGINE_THINKING || nEngineMode == ENGINE_ANALYZING || nEngineMode == ENGINE_PONDERING)
		{
			NotHandled();
			PromptForInput();
			return;
		}

		KillProcesses();

		if (command[5] == '=')
			nCPUs = atoi(&command[6]);
		else
			sscanf(line, "%s %d", command, &nCPUs);
		if (nCPUs < 1)
			nCPUs = 1;
		if (nCPUs > MAX_CPUS)
			nCPUs = MAX_CPUS;

		StartProcesses(nCPUs);

        if (bLog)
            fprintf(logfile, "Now using %d processes\n", nCPUs);

        printf("Now using %d processes\n\n", nCPUs);

        PromptForInput();
        return;
	}
#endif

    if (!strcmp(command, "perft"))
    {
#if USE_SMP
		if (bSlave)
			return;
#endif

        int	depth = 0;
        ULONGLONG	starttime;

        if (nEngineMode == ENGINE_THINKING || nEngineMode == ENGINE_ANALYZING || nEngineMode == ENGINE_PONDERING)
		{
			NotHandled();
			PromptForInput();
			return;
		}

        sscanf(line, "%s %d", command, &depth);

		if (depth <= 0)
			depth = 1;

        starttime = GetTickCount64();
        nPerftMoves = doBBPerft(depth, &bbBoard, FALSE);
#if USE_BULK_COUNTING
        printf("Using bulk counting... ");
#endif

        printf("perft %d = %llu in %.2f seconds\n", depth, nPerftMoves, (float)((GetTickCount64() - starttime)) / 1000);

#if !USE_BULK_COUNTING
        printf("%ld KNPS\n", nPerftMoves / (GetTickCount64() - starttime));
#endif

        PromptForInput();
        return;
    }

    if (!strcmp(command, "divide"))
    {
#if USE_SMP
		if (bSlave)
			return;
#endif

        int	depth;
        ULONGLONG	starttime;

        if (nEngineMode == ENGINE_THINKING || nEngineMode == ENGINE_ANALYZING || nEngineMode == ENGINE_PONDERING)
		{
			NotHandled();
			PromptForInput();
			return;
		}

        sscanf(line, "%s %d", command, &depth);

		if (depth <= 0)
			depth = 1;

#if USE_BULK_COUNTING
		printf("Using bulk counting...\n");
#endif
		starttime = GetTickCount64();
        nPerftMoves = doBBPerft(depth, &bbBoard, TRUE);
        printf("perft %d = %I64u in time %.2f\n", depth, nPerftMoves, (float)((GetTickCount64() - starttime)) / 1000);

        PromptForInput();
        return;
    }

	if (!strcmp(command, "rpt"))	// run perft test
	{
#if USE_SMP
		if (bSlave)
			return;
#endif
		int x;
		ULONGLONG alltime, starttime;

#if USE_BULK_COUNTING
		printf("Using bulk counting...\n");
#endif
		alltime = GetTickCount64();
		for (x = 0; x < NUM_PERFT_TESTS; x++)
		{
			bbNewGame(&bbBoard);
			BBForsytheToBoard(perft_tests[x].fen, &bbBoard);
			bbBoard.inCheck = BBKingInDanger(&bbBoard, bbBoard.sidetomove);
			dwInitialPosSignature = bbBoard.signature = GetBBSignature(&bbBoard);

			printf("%d) %s - ", x+1, perft_tests[x].fen);
			starttime = GetTickCount64();
			nPerftMoves = doBBPerft(perft_tests[x].depth, &bbBoard, FALSE);

			printf("perft %d = %I64u in %.2f seconds - ", perft_tests[x].depth, nPerftMoves, (float)((GetTickCount64() - starttime)) / 1000);
			if (nPerftMoves != perft_tests[x].value)
				printf("FAILED! Should be %I64u\n", perft_tests[x].value);
			else
				printf("passed\n");
		}

		printf("Total Time = %.2f seconds\n", (float)((GetTickCount64() - alltime)) / 1000);
		bbNewGame(&bbBoard);
		PromptForInput();
		return;
	}

    if (!strcmp(command, "eval"))
    {
#if USE_SMP
		if (bSlave)
			return;
#endif

        if (nEngineMode != ENGINE_IDLE)
		{
			NotHandled();
			PromptForInput();
			return;
		}

        int	nResult;

#if USE_EGTB
        if (tb_available && (BitCount(bbBoard.bbOccupancy) <= 5))
			nResult = GaviotaTBProbe(&bbBoard, FALSE);
        else
#endif
			nResult = BBEvaluate(&bbBoard, -MAX_WINDOW, MAX_WINDOW);

        printf("score = %d\n", nResult);

        if (bbBoard.sidetomove == BLACK)
			nResult *= -1;

        printf("static evaluation of %s = %d, sig = %016I64X\n", BBBoardToForsythe(&bbBoard, 0, line), nResult, GetBBSignature(&bbBoard));

        PromptForInput();

        if (bLog)
			fprintf(logfile, "< Finished eval\n");

        return;
    }

    if (!strcmp(command, "see"))
    {
        WORD		nNumMoves;
        CHESSMOVE	cmSEEMoveList[MAX_LEGAL_MOVES];
        char        from[3], to[3];
        int         x, fsquare, tsquare;

        BBGenerateAllMoves(&bbBoard, cmSEEMoveList, &nNumMoves, FALSE);

        sscanf(line, "%s %s %s", command, from, to);
        fsquare = SqNameToSq(from);
        tsquare = SqNameToSq(to);

        for (x = 0; x < nNumMoves; x++)
        {
            if ((cmSEEMoveList[x].fsquare == fsquare) && (cmSEEMoveList[x].tsquare == tsquare))
                break;
        }
        if (x == nNumMoves)
            printf("Move Not Found! %d moves, from=%d, to=%d\n", nNumMoves, fsquare, tsquare);
        else
        {
            bbEvalBoard = bbBoard;
            printf("SEE Val of %s%s = %d\n", from, to, BBSEEMove(&cmSEEMoveList[x], bbBoard.sidetomove));
        }

        PromptForInput();

        return;
    }

#if USE_EGTB
	if (!strcmp(command, "tb"))
	{
#if USE_SMP
		if (!bSlave)
			SendSlavesString(command);
#endif

		if (tb_available)
		{
			printf("Tablebase support is now OFF\n");
			tb_available = FALSE;
		}
		else if (!bNoTB)
		{
			printf("Tablebase support is now ON\n");
			tb_available = TRUE;
		}
		else
			printf("Gaviota Tablebases not available!\n");

		PromptForInput();
		return;
	}
#endif

	if (!strcmp(command, "quit"))
    {
#if USE_SMP
		if (!bSlave)
		{
			SendSlavesString(command);
			// Wait for all slave processes to exit before tearing down shared memory
			for (int n = 0; n < nCPUs - 1; n++)
			{
				if (pi[n].hProcess)
					WaitForSingleObject(pi[n].hProcess, 1000);  // 1 second timeout per slave
			}
#endif
#if USE_HASH
	        CloseHash();
#endif
#if USE_EGTB
	        GaviotaTBClose();
#endif
#if USE_SMP
	}
#endif

		if (bLog)
		{
			fflush(logfile);
			fclose(logfile);
		}

		exit(0);
    }

    if (!strcmp(command, "exit"))
    {
        if (nEngineMode == ENGINE_ANALYZING)
		{
#if USE_SMP
			if (!bSlave)
				SendSlavesString(command);
#endif
			nEngineMode = ENGINE_IDLE;
			nEngineCommand = STOP_THINKING;
			nCompSide = NO_SIDE;

            if (bLog)
                fflush(logfile);

			return;
		}
		else
		{
#if USE_SMP
			if (!bSlave)
			{
				SendSlavesString(command);
				// Wait for all slave processes to exit before tearing down shared memory
				for (int n = 0; n < nCPUs - 1; n++)
				{
					if (pi[n].hProcess)
						WaitForSingleObject(pi[n].hProcess, 1000);  // 1 second timeout per slave
				}
#endif
#if USE_HASH
				CloseHash();
#endif
#if USE_EGTB
				GaviotaTBClose();
#endif
#if USE_SMP
			}
#endif

			if (bLog)
            {
                fflush(logfile);
                fclose(logfile);
            }
			exit(0);
		}
    }

    if (!strcmp(command, "go"))
    {
#if USE_SMP
		if (bSlave)
			return;
#endif

        if (nEngineMode != ENGINE_IDLE)
		{
			NotHandled();
			PromptForInput();
			return;
		}

        nCompSide = bbBoard.sidetomove;

        if (bLog)
	        fprintf(logfile, "< Finished go\n");
        return;
    }

#if USE_SMP
	if (!strcmp(command, "stop"))	// special command to tell slaves to stop thinking
	{
		if (bSlave && (nEngineMode == ENGINE_ANALYZING))
		{
			nEngineMode = ENGINE_IDLE;
			nEngineCommand = STOP_THINKING;
			nCompSide = NO_SIDE;
		}

		return;
	}
#endif

    if (!strcmp(command, "force"))
    {
#if USE_SMP
		if (!bSlave)
			SendSlavesString((char *)"stop");
#endif

        if (nEngineMode == ENGINE_ANALYZING)
		{
			NotHandled();
			PromptForInput();
			return;
		}

        if ((nEngineMode == ENGINE_THINKING) || (nEngineMode == ENGINE_PONDERING))
			nEngineCommand = STOP_THINKING;

		if (nEngineMode == ENGINE_PONDERING)	// have to back out the pondering move before setting the engine idle
		{
			bbBoard = bbPonderRestore;
			ZeroMemory(&cmGameMoveList[--nGameMove], sizeof(CHESSMOVE));
		}

        nCompSide = NO_SIDE;
        PromptForInput();

        if (bLog)
	        fprintf(logfile, "< Finished force\n");
        return;
    }

    if (!strcmp(command, "white"))
    {
#if USE_SMP
		if (bSlave)
			return;
#endif
        if (nEngineMode == ENGINE_ANALYZING)
		{
			NotHandled();
			PromptForInput();
			return;
		}

        if ((nEngineMode == ENGINE_THINKING) || (nEngineMode == ENGINE_PONDERING))
			nEngineCommand = STOP_THINKING;

        bbBoard.sidetomove = WHITE;
        nCompSide = BLACK;
        PromptForInput();

        if (bLog)
	        fprintf(logfile, "< Finished white\n");
        return;
    }

    if (!strcmp(command, "black"))
    {
#if USE_SMP
		if (bSlave)
			return;
#endif
        if (nEngineMode == ENGINE_ANALYZING)
		{
			NotHandled();
			PromptForInput();
			return;
		}

        if ((nEngineMode == ENGINE_THINKING) || (nEngineMode == ENGINE_PONDERING))
	        nEngineCommand = STOP_THINKING;

        bbBoard.sidetomove = BLACK;
        nCompSide = WHITE;
        PromptForInput();

        if (bLog)
			fprintf(logfile, "< Finished black\n");
        return;
    }

    if (!strcmp(command, "playother"))
    {
#if USE_SMP
		if (bSlave)
			return;
#endif
        if (nEngineMode == ENGINE_ANALYZING)
		{
			NotHandled();
			PromptForInput();
			return;
		}

        if ((nEngineMode == ENGINE_THINKING) || (nEngineCommand == ENGINE_PONDERING))
	        nEngineCommand = STOP_THINKING;

        nCompSide = OPPONENT(bbBoard.sidetomove);
        PromptForInput();

        if (bLog)
		    fprintf(logfile, "< Finished playother\n");
        return;
    }

    if (!strcmp(command, "?"))
    {
#if USE_SMP
		if (bSlave)
			return;
#endif
        if ((nEngineMode == ENGINE_ANALYZING) || (nEngineMode == ENGINE_PONDERING))
		{
			NotHandled();
			PromptForInput();
			return;
		}

        if (nEngineMode == ENGINE_THINKING)
	        nEngineCommand = END_THINKING;

        PromptForInput();

        if (bLog)
			fprintf(logfile, "< Finished ?\n");
        return;
    }

    if (!strcmp(command, "st"))
    {
#if USE_SMP
		if (bSlave)
			return;
#endif
        sscanf(line, "st %d", &nThinkTime);
		bExactThinkNodes = FALSE;
        bExactThinkTime = TRUE;
        bExactThinkDepth = FALSE;
        nCheckNodes = 0xFFFF;

        if (bLog)
	        fprintf(logfile, "< Finished st\n");
        PromptForInput();
        return;
    }

	if (!strcmp(command, "nps"))
	{
#if USE_SMP
		if (bSlave)
			return;
#endif
		sscanf(line, "nps %d", &nThinkNodes);
		nThinkNodes *= nThinkTime;
		bExactThinkNodes = TRUE;
		bExactThinkTime = FALSE;
		bExactThinkDepth = FALSE;
		nCheckNodes = 0x3FF;	// check every 1K nodes, as usually this command is only given when requesting a very small number of nodes before making a move

		if (bLog)
			fprintf(logfile, "< Finished nps\n");
		PromptForInput();
		return;
	}

	if (!strcmp(command, "sd"))
    {
#if USE_SMP
		if (bSlave)
			return;
#endif
        sscanf(line, "sd %d", &nThinkDepth);
		bExactThinkNodes = FALSE;
		bExactThinkDepth = TRUE;
        bExactThinkTime = FALSE;
        nCheckNodes = 0xFFFF;

        if (bLog)
	        fprintf(logfile, "< Finished sd\n");
        PromptForInput();
        return;
    }

    if (!strcmp(command, "level"))
    {
#if USE_SMP
		if (bSlave)
			return;
#endif
        char	szTime[16];
		float	increment;

        // Myrddin doesn't have an internal clock, and gets all of its clock info from the "time" command. However,
        // for Fischer style controls, we can add a extra time per move (I've chosen 90% of the increment, just to
        // save a little buffer)
        sscanf(line, "%s %d %s %f", command, &nLevelMoves, szTime, &increment);

        nFischerInc = (int)(increment * 900.0);	// convert to milliseconds and take most of it, just to be safe
        bExactThinkTime = FALSE;
        bExactThinkDepth = FALSE;

        if (nEngineMode != ENGINE_THINKING)
            PromptForInput();

        if (bLog)
            fprintf(logfile, "< Finished level, nFischerInc = %d, nLevelMoves = %d\n", nFischerInc, nLevelMoves);
        return;
    }

    if (!strcmp(command, "time"))
    {
#if USE_SMP
		if (bSlave)
			return;
#endif
        int	nTime, nDivisor;

        // GetTickCount64() returns 1000's of a second, but Winboard uses 100's of a second
        // so multiply what Winboard reports by 10 to match that scale. Then divide
        // by CLOCK_TO_USE so that, by default, the engine thinks for no more than 1/Nth of the
        // available time.
        sscanf(line, "time %d", &nTime);
        nDivisor = CLOCK_TO_USE;

        if (nTime <= 0)
        {
            if (bLog)
                fprintf(logfile, "Clock is negative = %d!\n", nTime);

            nClockRemaining = 0;	// somehow the game is still going even though we're out of time,
            // so use as little time as possible
        }
        else
            nClockRemaining = nTime * 10;

		nClockRemaining -= TIME_BANK;	// use a safety "bank", primarily for bullet time controls
		if (nClockRemaining <= 0)
            nClockRemaining = 0;

		if (nClockRemaining <= PANIC_THRESHHOLD)
			nDivisor = PANIC_CLOCK_TO_USE;

        if (nFischerInc > 0)	// Fischer controls
            nThinkTime = (nClockRemaining / nDivisor) + nFischerInc;
        else if (nLevelMoves > 0)	// Moves/Minutes
        {
            nMovesBeforeControl = nLevelMoves - (((nGameMove + 1) / 2) % nLevelMoves);

            nThinkTime = nClockRemaining / nMovesBeforeControl;
        }
        else	// Game in N Minutes
            nThinkTime = (nClockRemaining / nDivisor);

        // check
        if (nThinkTime / 1000 >= 60) // ten seconds or more to think, check every 64K nodes (about 20x per second)
            nCheckNodes = 0xFFFF;
        else if (nThinkTime / 1000 >= 2) // two seconds = check every 32K nodes
            nCheckNodes = 0x7FFF;
        else
            nCheckNodes = 0x3FFF;	// less than two seconds = check every 16K nodes

        PromptForInput();

        if (bLog)
            fprintf(logfile, "< Finished time -- nThinkTime = %d, nGameMove = %d\n", nThinkTime, nGameMove);
        return;
    }

    if (!strcmp(command, "undo"))
    {
#if USE_SMP
		if (!bSlave)
			SendSlavesString(command);
#endif
        if (nGameMove == 0)
        {
            printf("No moves to undo!\n");
            if (nEngineMode != ENGINE_ANALYZING)
                PromptForInput();
            return;
        }

        if ((bStoreCommand == FALSE) &&
                ((nEngineMode == ENGINE_THINKING) || (nEngineMode == ENGINE_ANALYZING) || (nEngineMode == ENGINE_PONDERING)))
        {
            nEngineCommand = END_THINKING;
            bStoreCommand = TRUE;
            return;
        }

        BBUnMakeMove(&cmGameMoveList[nGameMove-1], &bbBoard, TRUE);

        // undo is permanent!
        ZeroMemory(&cmGameMoveList[--nGameMove], sizeof(CHESSMOVE));

        nCompSide = NO_SIDE;
        if (nEngineMode != ENGINE_ANALYZING)
            PromptForInput();

        if (bLog)
            fprintf(logfile, "< Finished undo\n");

        bStoreCommand = FALSE;
        return;
    }

    if (!strcmp(command, "post"))
    {
#if USE_SMP
		if (bSlave)
			return;
#endif
        if (nEngineMode == ENGINE_ANALYZING)
        {
            NotHandled();
            PromptForInput();
            return;
        }

        bPost = TRUE;
        if ((nEngineMode != ENGINE_THINKING) && (nEngineMode != ENGINE_PONDERING))
            PromptForInput();

        if (bLog)
            fprintf(logfile, "< Finished post\n");
        return;
    }

    if (!strcmp(command, "nopost"))
    {
#if USE_SMP
		if (bSlave)
			return;
#endif
        if (nEngineMode == ENGINE_ANALYZING)
        {
            NotHandled();
            PromptForInput();
            return;
        }

        bPost = FALSE;
        if ((nEngineMode != ENGINE_THINKING) && (nEngineMode != ENGINE_PONDERING))
            PromptForInput();

        if (bLog)
            fprintf(logfile, "< Finished nopost\n");
        return;
    }

    if (!strcmp(command, "result"))
    {
#if USE_SMP
		if (bSlave)
			return;
#endif
        if (nEngineMode == ENGINE_ANALYZING)
        {
            NotHandled();
            return;
        }

        if ((nEngineMode == ENGINE_THINKING) || (nEngineMode == ENGINE_PONDERING))
            nEngineCommand = STOP_THINKING;
        nCompSide = NO_SIDE;

        PromptForInput();

        if (bLog)
            fprintf(logfile, "< Finished result\n");

        if (bKibitz)
            printf("tellics kibitz Good Game!\n");

        return;
    }

    if (!strcmp(command, "analyze"))
    {
        nEngineMode = ENGINE_ANALYZING;
        nThinkTime = 0xFFFFFFFF;
		if (bSlave)
			nCheckNodes = 0x3FFF;	// slaves need to check often for input, so every 32K nodes (about 50x per second)
		else
			nCheckNodes = 0x1FFFF;	// every 128K nodes, about 10x second, should be enough
#if USE_HASH
        ClearHash();
#endif

        if (bLog)
            fprintf(logfile, "< Finished analyze\n");
        return;
    }

    if (!strcmp(command, "."))
    {
        if (nEngineMode == ENGINE_ANALYZING)
            printf("update command not implemented\n");

        if (bLog)
            fprintf(logfile, "< Finished .\n");
        return;
    }

    if (!strcmp(command, "hard"))
    {
#if USE_SMP
		if (bSlave)
			return;
#endif
        bPondering = TRUE;
        PromptForInput();

        if (bLog)
            fprintf(logfile, "< Finished hard\n");
        return;
    }

    if (!strcmp(command, "easy"))
    {
#if USE_SMP
		if (bSlave)
			return;
#endif
        bPondering = FALSE;
        PromptForInput();

        if (bLog)
            fprintf(logfile, "< Finished easy\n");
        return;
    }

    if (!strcmp(command, "computer"))
    {
#if USE_SMP
		if (bSlave)
			return;
#endif
        bComputer = TRUE;
		bKibitz = TRUE;
        PromptForInput();

        if (bLog)
            fprintf(logfile, "< Finished computer\n");
        return;
    }

    if (!strcmp(command, "otim") ||
        !strcmp(command, "ping") ||
        !strcmp(command, "random") ||
        !strcmp(command, "accepted") ||
        !strcmp(command, "rejected") ||
		!strcmp(command, "variant") ||
		!strcmp(command, "usermove") ||
        !strcmp(command, "name") ||
        !strcmp(command, "ics") ||
        !strcmp(command, "pause") ||
        !strcmp(command, "resume") ||
        !strcmp(command, "rating") ||
        !strcmp(command, "draw") ||
        !strcmp(command, "remove") ||
        !strcmp(command, "hint") ||
        !strcmp(command, ".") ||
        !strcmp(command, "edit"))
    {
        if (bLog)
            fprintf(logfile, "< %s not supported\n", command);

        if (nEngineMode != ENGINE_THINKING)
            PromptForInput();

        return;
    }

    // we probably have a move from the opponent, or a move from the GUI in force mode
    {
        CHESSMOVE	cmTempMoveList[MAX_LEGAL_MOVES];
        char		moveString[8];
        BOOL		bMoveMade = FALSE;
        WORD		nNumMoves;
        int			n;

        if (bLog)
            fprintf(logfile, "In move handling with %s\n", command);

        if (nEngineMode == ENGINE_THINKING)
        {
            NotHandled();
            return;
        }

        if ((nEngineMode == ENGINE_ANALYZING) && (bStoreCommand == FALSE))
        {
            // we need to stop the engine analyzing before making the move, or things will get ugly
            nEngineCommand = STOP_THINKING;
            bStoreCommand = TRUE;
            nCompSide = NO_SIDE;
            return;
        }

        if (bLog)
        {
            fprintf(logfile, "We just got a move -- nSideToMove = %d, nEngineMode == %d, nEngineCommand = %d\n",
                    bbBoard.sidetomove, nEngineMode, nEngineCommand);
        }

        if (nEngineMode == ENGINE_PONDERING)
        {
            if (bLog)
                fprintf(logfile, "Backing out the pondering move\n");

            // back out the pondering move
			bbBoard = bbPonderRestore;
            ZeroMemory(&cmGameMoveList[--nGameMove], sizeof(CHESSMOVE));
        }

        BBGenerateAllMoves(&bbBoard, cmTempMoveList, &nNumMoves, FALSE);

        // compare the received move against all legal moves
		for (n = 0; n < nNumMoves; n++)
        {
            MoveToString(moveString, &cmTempMoveList[n], FALSE);

			if (!strnicmp(moveString, command, strlen(moveString)))	// we've found our move
            {
#if USE_SMP
				if (!bSlave)
					SendSlavesString(moveString);
#endif

                // make the move on the board and update the official game movelist
                BBMakeMove(&cmTempMoveList[n], &bbBoard, TRUE);

                if (bLog)
                    fprintf(logfile, "< move accepted: %s, nFifty=%d\n", moveString, bbBoard.fifty);

                cmTempMoveList[n].dwSignature = bbBoard.signature;
                cmGameMoveList[nGameMove++] = cmTempMoveList[n];

                // check for draw
                if (GamePositionRepeated(cmTempMoveList[n].dwSignature))
                {
                    if (bLog)
                        fprintf(logfile, "1/2-1/2 {Draw by Repetition}\n");

                    printf("1/2-1/2 {Draw by Repetition}\n");
                }
                else if (bbBoard.fifty >= 100)
                {
                    if (bLog)
                        fprintf(logfile, "1/2-1/2 {Draw by 50-move rule}\n");

                    printf("1/2-1/2 {Draw by 50-move rule}\n");
                }
                else if (BoardIsMaterialDraw(&bbBoard))
                {
                    if (bLog)
                        fprintf(logfile, "1/2-1/2 {Draw by Insufficient Material}\n");

                    printf("1/2-1/2 {Draw by Insufficient Material}\n");
                }

                bMoveMade = TRUE;
                break;
            }
        }

        if (bMoveMade == FALSE)
        {
            printf("< Illegal move/command:%s\n", command);

            if (bLog)
			{
				char	buf[128];

                fprintf(logfile, "< Illegal move/command:%s\n", command);
				fprintf(logfile, "    FEN is %s\n", BBBoardToForsythe(&bbBoard, 0, buf));
			}
        }
        else if (nEngineMode == ENGINE_PONDERING)
        {
            if ((cmTempMoveList[n].fsquare == cmPonderMove.fsquare) &&
                    (cmTempMoveList[n].tsquare == cmPonderMove.tsquare) &&
                    (cmTempMoveList[n].moveflag == (cmPonderMove.moveflag & ~MOVE_SEARCHED)))
            {
                // we got a hit on the ponder move
                if (bLog)
                    fprintf(logfile, "Ponder hit!\n");

                nPonderTime = (unsigned int)(GetTickCount64() - nThinkStart);

                nEngineMode = ENGINE_THINKING;
#if USE_OPENING_BOOK
                // now check to see if there is a book move
                BBBoardToForsythe(&bbBoard, 0, EPD);
                FIND_OPENING();
                if (*FROM)
                {
                    nEngineCommand = STOP_THINKING;
                    bInBook = TRUE;
                }
#else
				nEngineCommand = STOP_THINKING;
				bInBook = FALSE;
#endif
            }
            else
            {
                // no hit on the ponder move, start thinking as normal
                if (bLog)
                    fprintf(logfile, "No Ponder hit!\n");

				nEngineCommand = END_THINKING;
            }
        }

        if ((nEngineMode != ENGINE_ANALYZING) && (nEngineMode != ENGINE_PONDERING))
            PromptForInput();

        bStoreCommand = FALSE;
    }

    return;
}

/*========================================================================
** PrintPV -- Display a PV
**========================================================================
*/
void PrintPV(int nPVEval, int nSideToMove, char comment, BOOL bPrintKibitz)
{
    int			n;
    char		moveString[24];
	char		buf[1024]={0};
	unsigned long long	nNodes = nSearchNodes;

    if ((nEngineMode == ENGINE_ANALYZING) && (nSideToMove == BLACK))
        nPVEval = -nPVEval;

#if USE_SMP
	if (!bSlave)
	{
		for (n = 0; n < nCPUs - 1; n++)
			nNodes += smSharedMem->sdSlaveData[n].nSearchNodes;
	}
#endif

	if (bUCI)
	{
		ULONGLONG	nTime = GetTickCount64() - nThinkStart;

		if (abs(nPVEval) >= CHECKMATE - 1024)
			sprintf(buf, "info depth %d score mate %d", nDepth, (nPVEval < 0 ? -1 : 1) * ((CHECKMATE - abs(nPVEval) + 1) / 2));
		else
			sprintf(buf, "info depth %d score cp %d", nDepth, nPVEval);

		if (comment)
			strcat(buf, (comment == '!') ? " lowerbound" : " upperbound");

		sprintf(buf + strlen(buf), " time %llu nodes %llu", nTime, nNodes);
		if (nTime > 0)
			sprintf(buf + strlen(buf), " nps %llu", nNodes * 1000 / nTime);
		strcat(buf, " pv");

		for (n = 0; n < evalPV.pvLength; n++)
		{
			if (nPVEval + n >= CHECKMATE)
				break;

			strcat(buf, " ");
			strcat(buf, PVMoveToString(moveString, &evalPV.pv[n], FALSE));
			if (comment)
				break;
		}

		if (bPost)
			printf("%s\n", strlwr(buf));
		if (bLog)
			fprintf(logfile, "%s\n", buf);
		fflush(stdout);
		return;
	}

    sprintf(buf, "%2d %6d %6I64u %12llu ", nDepth, nPVEval, (GetTickCount64()-nThinkStart) / 10, nNodes);

    if (nEngineMode == ENGINE_PONDERING)
    {
        strcat(buf, "(");
        MoveToString(moveString, &cmPonderMove, FALSE);
        strcat(buf, moveString);
        strcat(buf, ") ");
    }

    for (n = 0; n < evalPV.pvLength; n++)
    {
        if (nPVEval + n >= CHECKMATE)
            break;

        PVMoveToString(moveString, &evalPV.pv[n], FALSE);
        strcat(buf, moveString);
		if ((n == 0) && comment)
		{
			moveString[0] = comment;
			moveString[1] = '\0';
			strcat(buf, moveString);
		}
        strcat(buf, " ");
		if (comment)
			break;
	}

    if ((GetTickCount64() - nThinkStart) > 0)
    {
        sprintf(moveString, "(%lld KNPS)", nNodes / (GetTickCount64() - nThinkStart));
        strcat(buf, moveString);
    }

	if ((abs(nPVEval) >= CHECKMATE - 1024) && (!comment))
	{
		if (((CHECKMATE - abs(nPVEval)) / 2) > 0)	// don't announce "Mate in 0"
		{
			int val = (CHECKMATE - abs(nPVEval) + 1) / 2;

			if (nPVEval < 0)
				val = -val;

			sprintf(moveString, "(Mate in %d) ", val);
			strcat(buf, moveString);
		}
	}
	
	strcat(buf, "\n");

    if (bPost && !bSlave)
        printf("%s", buf);

    if (!bSlave && (bKibitz || bComputer) && bPrintKibitz)
    {
        printf("tellics kibitz %s\n", buf);
        if (nPVEval >= CHECKMATE - 1024)
            if (((CHECKMATE - nPVEval - 1) / 2) > 0)	// don't announce "Mate in 0"
                printf("tellics kibitz Mate in %d\n", (CHECKMATE - nPVEval - 1) / 2);
    }
    if (bLog)
        fprintf(logfile, "%s", buf);

#if SHOW_QS_NODES
        printf("%12llu qnodes - %d pct\n", nQNodes, (nQNodes * 100 / nSearchNodes));
#endif

    fflush(stdout);
}

#if USE_SMP
/*========================================================================
** StartProcesses -- starts a number of slave processes for SMP support
**========================================================================
*/
void StartProcesses(int nCPUs)
{
	if ((nCPUs > 1) && !bSlave)
	{
		int		n;
		char	commandline[256];

		// create slave processes
		for (n = 0; n < nCPUs - 1; n++)
		{
			ZeroMemory(&si, sizeof(STARTUPINFO));
			si.cb = sizeof(si);
			ZeroMemory(&pi[n], sizeof(pi[n]));

			sprintf(commandline, "\"%s\" slave sharedmem=%s sharedhash=%s numslave=%d hashsize=%d", szProgName, szSharedMemName, szSharedHashName, n, (int)(dwHashSize >> 15));
#if DEBUG_SMP
			printf("Launching slave process %d with '%s'\n", n, commandline);
#endif

			// Start the child process. 
			if( !CreateProcess( NULL,   // No module name (use command line)
				commandline,        // Command line
				NULL,           // Process handle not inheritable
				NULL,           // Thread handle not inheritable
				FALSE,          // Set handle inheritance to FALSE
#if DEBUG_SMP
				CREATE_NEW_CONSOLE,
#else
				CREATE_NO_WINDOW,              // No creation flags
#endif
				NULL,           // Use parent's environment block
				NULL,           // Use parent's starting directory 
				&si,            // Pointer to STARTUPINFO structure
				&pi[n] )        // Pointer to PROCESS_INFORMATION structure
			) 
			{
				printf( "CreateProcess failed (%d).\n", (int)GetLastError() );
			}
		}
	}
}

/*========================================================================
** KillProcesses -- kill all SMP processes on shutdown
**========================================================================
*/
void KillProcesses(void)
{
	// this is just in case the program was terminated via the dos box
	int n;

	for (n = 0; n < nCPUs - 1; n++)
	{
        TerminateProcess(pi[n].hProcess, 0); // Don't use force, just get a bigger hammer.
		CloseHandle(pi[n].hThread);
		CloseHandle(pi[n].hProcess);
	}
}
#endif

void cleanup(void)
{
	if (bLog)
	{
		fflush(logfile);
		fclose(logfile);
	}
}

/*========================================================================
** main - initialize and main loop handling console input/output and calls
** to search
**========================================================================
*/
#if USE_SMP
int main(int argc, char *argv[])
#else
int main(void)
#endif
{
    bLog = bKibitz = FALSE;

#if USE_SMP
	strcpy(szProgName, argv[0]);
	ParseCommandline(argc, argv);
#if DEBUG_SMP
	if (bSlave)
		printf("This is slave number %d\n", nSlaveNum);
#endif
#endif
    ParseIniFile();
	
	_timeb  tb;
	_ftime(&tb);

	srand((unsigned int)GetCurrentProcessId() + tb.millitm);

	atexit(cleanup);

    if (bLog)
    {
        char	fn[128];

        _mkdir("logs");
		sprintf(fn, "logs\\Myrddin-%lld-%d-%s%d.log", (long long) tb.time, tb.millitm, (bSlave ? "slave" : ""), nSlaveNum+1);
        logfile = fopen(fn, "w+");

        if (!logfile)
            bLog = FALSE;
		else
		{
			fprintf(logfile, "%s - %-14s\n", szVersion, szInfo);
			fprintf(logfile, "log=%d, kibitz=%d, resign=%d, hashsize=%lld, cores=%d\n", bLog, bKibitz, nResignVal, dwHashSize, nCPUs);
#if USE_EGTB
			fprintf(logfile, "egtbcomp = %d, egtbfolder = %s", nEGTBCompressionType, szEGTBPath);
#endif
		}
    }

    bPost = TRUE;		// only for debugging convenience, should be OFF by default, but most engines seem to do this anyway
    bPondering = FALSE;	// no default is specified in the Winboard spec, but this is less annoying to users, I guess
    bXboard = FALSE;	// assume we're not using a Winboard interface until told

    // default time management values if we don't get anything else
    nThinkTime = 1000;		// think for one second unless we're told otherwise
    nCheckNodes = 0x7FFF;	// every 32K nodes

    fflush(stdin);

	if (!bSlave)
	{
		printf("\n");
		printf("#-------------------------------#\n");
		printf("# %-13s - %-13s #\n", szVersion, szInfo);
		printf("# Copyright 2026 - John Merlino #\n");
		printf("# All Rights Reserved           #\n");
		printf("#-------------------------------#\n\n");
//		printf("feature done=0\n");	// just in case -- this shouldn't be harmful according to Tim Mann
	}

#if USE_HASH
    if (InitHash() == NULL)
    {
        printf("Unable to allocate hash table...exiting\n");
		fprintf(logfile, "Unable to allocate hash table...exiting\n");
		fflush(logfile);
        return(0);
    }
#endif

#if USE_SMP
	if (!bSlave)
	{
#if DEBUG_SMP
		printf("Launching %d process%s\n", nCPUs, (nCPUs > 1 ? "es" : ""));
#endif
		StartProcesses(nCPUs);
		atexit(KillProcesses);	// just in case the program was shut down via the dos box, this will cover all exit cases
	}
#endif

    initbitboards();
    InitThink();

	char nnFileName[32] = NN_FILE;
//	nn_convert();
	if (nn_load(nnFileName) == -1)
	{
		printf("Unable to load network data. Cannot continue\n");
		return(0);
	}

#if USE_OPENING_BOOK
	if (!bSlave)
	    INITIALIZE();	// prodeo book
#endif

#if USE_EGTB
	if (GaviotaTBInit() == EXIT_FAILURE)
		bNoTB = TRUE;
#endif

    bbNewGame(&bbBoard);

    bStoreCommand = FALSE;
    nEngineMode = ENGINE_IDLE;
    nEngineCommand = NO_COMMAND;
    nCompSide = NO_SIDE;
    bExactThinkTime = FALSE;
    bExactThinkDepth = FALSE;

	if (!bSlave)
	{
		InitializeInput();
		if (bXboard)
			printf("done=1\n");

#if USE_SMP
		int	x;

		// clear out slave communication data and set it to locked to wait for slaves to be ready
		for (x = 0; x < nCPUs - 1; x++)
		{
			ZeroMemory(&smSharedMem->sdSlaveData[x], sizeof(SLAVE_DATA));
			smSharedMem->sdSlaveData[x].bLocked = TRUE;
		}
#endif
	}
#if USE_SMP
	else
		smSharedMem->sdSlaveData[nSlaveNum].bLocked = FALSE;
#endif

    PromptForInput();

    // main engine/input loop
    for (;;)
    {
		if (!bSlave)
			fflush(stdout);
		else
			nCompSide = NO_SIDE;

        if (nEngineMode == ENGINE_ANALYZING)
            nCompSide = bbBoard.sidetomove;	// when analyzing, assume the engine is always on the move

        if (nCompSide == bbBoard.sidetomove)
        {
            char	moveString[12];
            int  	nEval;

            // time to choose a move
#if USE_OPENING_BOOK
            // get book move?
            *FROM = '\0';

            // book depth is max 60 plies
            if ((nEngineMode != ENGINE_ANALYZING) && (nEngineCommand != PONDER) && (nGameMove < 60) && (!bSlave))
            {
                BBBoardToForsythe(&bbBoard, 0, EPD);
                FIND_OPENING();
            }
#if DO_SELF_PLAY
			if ((nGameMove < SELF_PLAY_RANDOM_MOVES) || *FROM)
#else
            if (*FROM)	// we've got a book move
#endif
            {
                CHESSMOVE	cmTempMoveList[MAX_LEGAL_MOVES];
                char		bookString[8];
                WORD		nNumMoves;
                int			n;

                bInBook = TRUE;
                sprintf(bookString, "%s%s", strlwr(FROM), strlwr(TO));

                BBGenerateAllMoves(&bbBoard, cmTempMoveList, &nNumMoves, FALSE);
#if DO_SELF_PLAY
				int random_move = (rand() % nNumMoves);
#endif
                // find the book move in the list of legal moves
                for (n = 0; n < nNumMoves; n++)
                {
                    MoveToString(moveString, &cmTempMoveList[n], FALSE);

#if DO_SELF_PLAY
					if ((n == random_move) && (nGameMove < SELF_PLAY_RANDOM_MOVES))
#else
                    if (!strnicmp(moveString, bookString, strlen(moveString)))	// we've found our move
#endif
                    {
						cmChosenMove = cmTempMoveList[n];

                        MoveToString(moveString, &cmChosenMove, !bUCI);
                        if (bUCI)
                            UCIBestMove(moveString, FALSE);
                        else
                            printf("\n%s\n", moveString);
#if USE_SMP
						if (!bSlave)
						{
							MoveToString(moveString, &cmChosenMove, FALSE);
							SendSlavesString(moveString);
						}
#endif
                        fflush(stdout);

                        if (bKibitz || bComputer)
                            printf("tellics kibitz book move:%s\n", moveString);

                        if (bLog)
                            fprintf(logfile, "< book %s\n", moveString);

                        BBMakeMove(&cmChosenMove, &bbBoard, TRUE);
						cmChosenMove.dwSignature = bbBoard.signature;
                        cmGameMoveList[nGameMove++] = cmChosenMove;
                    }
                }
            }
            else	// no book move, time to think
#endif	// USE_OPENING_BOOK
            {
                CHESSMOVE	cmTempMoveList[MAX_LEGAL_MOVES];
                WORD		nNumMoves;
                BOOL		bFoundMate = FALSE;

                // initialize thinking params
                bInBook = FALSE;
                nThinkStart = GetTickCount64();
                nPonderTime = 0;
                nDepth = 1;
                nCurEval = nPrevEval = NO_EVAL;
                nSearchNodes = 0;
#if SHOW_QS_NODES
                nQNodes = 0;
#endif
#if USE_SMP
				ZeroSlaveNodes();
#endif

                if (nEngineMode != ENGINE_ANALYZING)
                {
                    if (bLog)
                        fprintf(logfile, "think start, setting to ENGINE_THINKING\n");

                    nEngineMode = ENGINE_THINKING;
                }

                if (nEngineCommand == PONDER)
                {
                    if (bLog)
                        fprintf(logfile, "think start, setting to ENGINE_PONDERING\n");

                    nEngineMode = ENGINE_PONDERING;
                    nCheckNodes = 0x7FFF;   // check often while pondering - about 50x per second
                }

                nEngineCommand = NO_COMMAND;

                BBGenerateAllMoves(&bbBoard, cmTempMoveList, &nNumMoves, FALSE);

#if USE_SMP
				if (!bSlave)
					SendSlavesString((char *)"analyze");
#endif

                // iterative depth loop
                do
                {
#if 1 // USE_SMP
                    if (bSlave)
                    {
                        if ((nSlaveNum+1) & 1)
                            nEval = Think(nDepth + 1);
                        else
                            nEval = Think(nDepth);
                    }
                    else
#endif
					    nEval = Think(nDepth);

                    // we've been told to jump out of the loop, either due to a command or time concerns
                    if ((nEngineCommand == STOP_THINKING) || (nEngineCommand == END_THINKING))
                        break;

                    if ((evalPV.pvLength == 0) && (prevDepthPV.pvLength == 0))	// no legal moves!
                    {
                        if ((nEngineMode == ENGINE_PONDERING) && !bUCI)
                        {
                            // back out the pondering move
                            if (bLog)
                                fprintf(logfile, "backing out the pondering move because there is no legal reply\n");

							bbBoard = bbPonderRestore;
                            ZeroMemory(&cmGameMoveList[--nGameMove], sizeof(CHESSMOVE));
                        }

                        if (nEngineMode == ENGINE_ANALYZING)
                        {
                            // stop analyzing as there are no legal moves, just loop in place waiting for a command
                            do
                            {
                                printf("<no legal moves ... waiting for command>\n");

                                if (bLog)
                                    fprintf(logfile, "<no legal moves ... waiting for command>\n");

                                CheckForInput(TRUE);
                                HandleCommand();
                                if ((nEngineCommand == STOP_THINKING) || (nEngineCommand == END_THINKING))
                                    break;

                            } while (1);
                        }

                        break;
                    }

                    // there's only one legal reply, so let's not waste time and just play the move
                    if ((nNumMoves == 1) && (nEngineMode == ENGINE_THINKING))
                    {
                        if (!bPondering && (nDepth >= 1))
                            break;	// not pondering, so depth 1 search is enough
                        if (bPondering && (nDepth >= 5))
                            break;	// search to depth 5 when pondering to guarantee a move to ponder on
                    }

                    // check for being near checkmate at the current depth - if we get it twice in a row, just play the move to save time
                    if ((nDepth >= 5) && (nEval >= CHECKMATE - nDepth) && (nEngineMode == ENGINE_THINKING))
                    {
                        if (bFoundMate)
                            break;
                        else
                            bFoundMate = TRUE;
                    }
                    else
                        bFoundMate = FALSE;

#if USE_EGTB
                    // if we have TBs and there are <=5 men on the board, just make the move
                    if (tb_available && (BitCount(bbBoard.bbOccupancy) <= 5) && (nEngineMode == ENGINE_THINKING))
                        break;
#endif

                    // are we at the requested search depth due to an "sd" command?
                    if (bExactThinkDepth && (nDepth >= nThinkDepth))
                        break;

                    nDepth++;

#if 0 // USE_SMP         // more aggressive depth adjustment for some child processes
                    if (bSlave)
                    {
                        if ((nSlaveNum & 1) == 0)
                            nDepth++;
                    }
#endif

                    if (((nEngineMode == ENGINE_PONDERING) || (nEngineMode == ENGINE_ANALYZING)) && (nDepth > MAX_DEPTH))
                    {
                        // we've reached our maximum depth. If we're on the move, we'll just make a move here. But if not,
                        // then just loop in place until a command/move is sent that bounces us out
                        do
                        {
                            printf("<max search depth reached ... waiting for command>\n");

                            if (bLog)
                                fprintf(logfile, "<max search depth reached ... waiting for command>\n");

                            CheckForInput(TRUE);
                            HandleCommand();
                            if ((nEngineCommand == STOP_THINKING) || (nEngineCommand == END_THINKING) ||
                                    (nEngineMode == ENGINE_THINKING))
                                break;

                        } while (1);
                    }
                }
                while (nDepth <= MAX_DEPTH);

                // we have a move, so play it and update the game board/movelist
                if ((evalPV.pvLength || (nEngineCommand == END_THINKING)) && (nEngineMode == ENGINE_THINKING) &&
                        (nEngineCommand != STOP_THINKING))
                {
                    if ((nEval == MAX_WINDOW) || (nEval == -MAX_WINDOW))
                        // in case the search for the current depth did not finish with its first move
                        PrintPV(nPrevPVEval, OPPONENT(bbBoard.sidetomove), '\0', TRUE);
                    else
                    {
                        PrintPV(nEval, OPPONENT(bbBoard.sidetomove), '\0', TRUE);
                        nPrevPVEval = nEval;
                    }

                    MoveToString(moveString, &cmChosenMove, !bUCI);

                    if (bUCI)
                        UCIBestMove(moveString, TRUE);
                    else
                        printf("\n%s\n", moveString);
#if USE_SMP
					if (!bSlave)
					{
						if (!bPondering)
							SendSlavesString((char *)"stop");

						MoveToString(moveString, &cmChosenMove, FALSE);
						SendSlavesString(moveString);
					}
#endif
                    fflush(stdout);

                    BBMakeMove(&cmChosenMove, &bbBoard, TRUE);

                    if (bLog)
                        fprintf(logfile, "< %s, nFifty=%d\n", moveString, bbBoard.fifty);

					cmChosenMove.dwSignature = bbBoard.signature;
                    cmGameMoveList[nGameMove++] = cmChosenMove;

                    // checkmate? (UCI GUIs detect the game result themselves)
                    if (bUCI)
                        ;
                    else if (nEval == (CHECKMATE - 1))
                    {
                        if (bLog)
                            fprintf(logfile, "%s {Checkmate}\n", (nCompSide == WHITE) ? "1-0" : "0-1");

                        printf("%s {Checkmate}\n", (nCompSide == WHITE) ? "1-0" : "0-1");
                    }
                    // check for draw
                    else if (GamePositionRepeated(cmChosenMove.dwSignature))
                    {
                        if (bLog)
                            fprintf(logfile, "1/2-1/2 {Draw by Repetition}\n");

                        printf("1/2-1/2 {Draw by Repetition}\n");
                    }
                    else if (bbBoard.fifty >= 100)
                    {
                        if (bLog)
                            fprintf(logfile, "1/2-1/2 {Draw by 50-move rule}\n");

                        printf("1/2-1/2 {Draw by 50-move rule}\n");
                    }
                    else if (BoardIsMaterialDraw(&bbBoard))
                    {
                        if (bLog)
                            fprintf(logfile, "1/2-1/2 {Draw by Insufficient Material}\n");

                        printf("1/2-1/2 {Draw by Insufficient Material}\n");
                    }

					// check for resign
					if ((nResignVal >= ROOK_VAL) && !bUCI) // don't let a user set the resign val below the value of a rook
					{
						if (nEval <= -nResignVal)
						{
							nResignMoves++;

							if (nResignMoves >= NUM_RESIGN_MOVES)
							{
								if (bLog)
									fprintf(logfile, "%s {Myrddin resigns}\n", (nCompSide == WHITE) ? "0-1" : "1-0");

								printf("resign\n");
								printf("%s {Myrddin resigns}\n", (nCompSide == WHITE) ? "0-1" : "1-0");
							}
						}
						else
							nResignMoves = 0;
					}
				}

                // there's no move, because the PV length is 0
                if ((evalPV.pvLength == 0) && (prevDepthPV.pvLength == 0) &&
                        (nEngineCommand != END_THINKING) && (nEngineMode != ENGINE_ANALYZING) &&
                        (nEngineCommand != ENGINE_PONDERING))
                {
                    // no legal moves, game over (stalemate or checkmate)
                    if (bUCI)
                        printf("bestmove 0000\n");
                    else if (BBKingInDanger(&bbBoard, nCompSide))
                        printf("I lost\n");
                    else
                        printf("1/2-1/2 {Stalemate}\n");

                    fflush(stdout);
                    nCompSide = NO_SIDE;	// tells the engine to stop
                }
            }

            if (bLog)
                fprintf(logfile, "Before Pondering Prep -- nEngineMode == %d, nEngineCommand = %d\n", nEngineMode, nEngineCommand);

            if (bPondering && !bInBook && (nEngineMode != ENGINE_PONDERING) && (nEngineMode != ENGINE_ANALYZING) &&
                    (nCompSide != NO_SIDE))
            {
                // prep for pondering
                CHESSMOVE	cmTempMoveList[MAX_LEGAL_MOVES];
                WORD		nNumMoves;

                // make the expected reply on the game board (if there is an expected reply)
				if (evalPV.pvLength > 1)
				{
					cmPonderMove.fsquare = evalPV.pv[1].fsquare;
					cmPonderMove.tsquare = evalPV.pv[1].tsquare;
					cmPonderMove.moveflag = evalPV.pv[1].moveflag;
				}
                else
                {
                    // check to see if the previous PV has the same move AND has an expected reply
                    if (prevDepthPV.pvLength > 1)
                    {
                        if ((evalPV.pv[0].fsquare == prevDepthPV.pv[0].fsquare) &&
                                (evalPV.pv[0].tsquare == prevDepthPV.pv[0].tsquare))
                        {
                            cmPonderMove.fsquare = prevDepthPV.pv[1].fsquare;
							cmPonderMove.tsquare = prevDepthPV.pv[1].tsquare;
							cmPonderMove.moveflag = prevDepthPV.pv[1].moveflag;
						}
                    }
                    else
                    {
                        if (bLog)
                            fprintf(logfile, "Bailing on pondering as there is no expected reply in the PV\n");

                        goto NoPonder;	// the PV has only one move in it, so there is no expected reply -- BAIL!
                    }
                }

				// save off the board so it can be restored after pondering is finished
				bbPonderRestore = bbBoard;

                BBMakeMove(&cmPonderMove, &bbBoard, TRUE);
                cmPonderMove.dwSignature = bbBoard.signature;
                cmGameMoveList[nGameMove++] = cmPonderMove;

                if (bLog)
                    fprintf(logfile, "Pondering on %s\n", MoveToString(moveString, &cmPonderMove, FALSE));

                // don't ponder if there are no legal replies to the expected move (e.g. checkmate)
                BBGenerateAllMoves(&bbBoard, cmTempMoveList, &nNumMoves, FALSE);

                if (nNumMoves)
                    nEngineCommand = PONDER;
                else
                {
                    // back out the ponder move
					bbBoard = bbPonderRestore;
					ZeroMemory(&cmGameMoveList[--nGameMove], sizeof(CHESSMOVE));
                }
            }

NoPonder:
            if ((nEngineMode != ENGINE_ANALYZING) && (nEngineCommand != PONDER))
            {
                if (bLog)
                    fprintf(logfile, "Engine holding...\n");

                PromptForInput();
                nEngineMode = ENGINE_IDLE;
                nEngineCommand = NO_COMMAND;
            }
        }

        if (bStoreCommand)
            HandleCommand();

        if ((nEngineMode != ENGINE_ANALYZING) && (nEngineCommand != PONDER) && (bbBoard.sidetomove != nCompSide))
        {
            if (bLog)
                fprintf(logfile, "waiting for input\n");

            CheckForInput(TRUE);
            HandleCommand();
        }
    }
}
