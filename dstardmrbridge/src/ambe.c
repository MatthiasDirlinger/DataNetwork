/*
 * ambe.c - AMBE+2 Umsetzung zwischen dem Motorola-IPSC-Format (drei
 * Rahmen zu 49 Bit) und dem DMR-Transportformat (drei Codewoerter zu
 * 72 Bit, Golay-geschuetzt).
 *
 * Reine Rechnung, keine externen Bibliotheken.
 */
#include <stdint.h>
#include <string.h>

#define FORMAT_DVSI34 0
#define FORMAT_MOTOTR 1

static uint32_t Fehlermuster_Golay_23_12[2048];

void Syndromberechnung(const uint32_t Codewort, uint16_t *Syndrom)
{
	register uint32_t codewort = Codewort;
	register uint16_t syndrom  = 0;

	for (short i=22; i>=0; --i) 
	{
		syndrom <<= 1;
		if ( codewort & (1<<i)  ) 
		{
			syndrom ^= 0x1;
		}
		if ( syndrom  & (1<<11) )
		{
			syndrom ^= 0x0C75;   // Generatorpolynom vom Golay(23,12)
		}
	}

	*Syndrom = syndrom & 0x7ff;
}

void init_Golay_23_12(void)
{
	register uint32_t Codewort;
	uint16_t Syndrom;

	// Das ist der fehlerfreie Fall
	Fehlermuster_Golay_23_12[0] = 0;

	// Alle Fehlermuster mit nur einem Fehler
	for (char i=0; i<23; ++i)
	{
		Codewort = 1<<i;
		Syndromberechnung(Codewort, &Syndrom);
		Fehlermuster_Golay_23_12[Syndrom] = Codewort;
	}

	// Alle Fehlermuster mit nur zwei Fehler
	for (char i=0; i<22; ++i)
	{
		for (char j=i+1; j<23; ++j)
		{
			Codewort = (1<<i) + (1<<j);
			Syndromberechnung(Codewort, &Syndrom);
			Fehlermuster_Golay_23_12[Syndrom] = Codewort;
		}
	}

	// Alle Fehlermuster mit nur drei Fehler
	for (char i=0; i<21; ++i)
	{
		for (char j=i+1; j<22; ++j)
		{
			for (char k=j+1; k<23; ++k)
			{
				Codewort = (1<<i) + (1<<j) + (1<<k);
				Syndromberechnung(Codewort, &Syndrom);
				Fehlermuster_Golay_23_12[Syndrom] = Codewort;
			}
		}
	}
}

void codiere_AMBEplus2_33(uint8_t* Sprachbits, uint8_t Eingabeformat, uint8_t* Nettobits)
{
	// Definiere wichtige Variablen
	register uint32_t A;    	// Golay codiertes Codewort des Blocks a
	register uint16_t a;    	// Die Infobits des Blocks u0

	register uint32_t B;    	// Golay codiertes Codewort des Blocks b
	register uint16_t b;    	// Die Infobits des Blocks u1

	register uint32_t C;    	// ungeschuetzte Bits des Blocks u2 und u3


	if ( Eingabeformat == FORMAT_DVSI34) 
	{
		// Extrahiere gemaess Tabelle 4 aus Nettobits[49]
		
		// Zunaechst a
		a = 0;
		for (int i=0; i<12; ++i)
		{
			a += Nettobits[i*3] << (11-i);
		}

		// Jetzt b
		b = 0;
		for (int i=0; i<2; ++i)
		{
			b += Nettobits[(4+i*3)+4*8] << (11-i);
		}

		for (int i=2; i<6; ++i)
		{
			b += Nettobits[(1+(i-2)*2)+5*8] << (11-i);
		}

		for (int i=6; i<12; ++i)
		{
			b += Nettobits[1+(i-6)*3] << (11-i);
		}

		// Jetzt C
		C = 0;
		for (int i=0; i<8; ++i)
		{
			C += Nettobits[(3+2*8)+i*3] << (24-i);
		}

		for (int i=8; i<11; ++i)
		{
			C += Nettobits[(2+5*8)+(i-8)*2] << (24-i);
		}

		C += Nettobits[6*8] << (24-11);

		for (int i=12; i<25; ++i)
		{
			C += Nettobits[2+(i-12)*3] << (24-i);
		}
	} else {	// Eingabeformat == FORMAT_MOTOTR
		// Zunaechst a
		a = 0;
		for (int i=0; i<12; ++i)
		{
			a += Nettobits[i] << (11-i);
		}

		// Jetzt b
		b = 0;
		for (int i=0; i<12; ++i)
		{
			b += Nettobits[12+i] << (11-i);
		}

		// Jetzt C
		C = 0;
		for (int i=0; i<25; ++i)
		{
			C += Nettobits[24+i] << (24-i);
		}
	}

	// Assembler freundlichere Schreibweise des aufwandsreduzierten
	// Golay-(24,12) Encoder
	A = 0;

	if (a & 0x0001) A ^= 6379;
	if (a & 0x0002) A ^= 10558;
	if (a & 0x0004) A ^= 19095;
	if (a & 0x0008) A ^= 36294;
	if (a & 0x0010) A ^= 66407;
	if (a & 0x0020) A ^= 132813;
	if (a & 0x0040) A ^= 265625;
	if (a & 0x0080) A ^= 525274;
	if (a & 0x0100) A ^= 1050548;
	if (a & 0x0200) A ^= 2101096;
	if (a & 0x0400) A ^= 4195899;
	if (a & 0x0800) A ^= 8391797;

	// Schreibe das korrigierte Codewort A in Sprachbits[72] wieder zurueck
	for (int i=0; i<9; ++i)
	{
		Sprachbits[  i*8] = ( A>>(23-i*2) ) & 0x1;
		Sprachbits[4+i*8] = ( A>>(22-i*2) ) & 0x1;
	}

	for (int i=9; i<12; ++i)
	{
		Sprachbits[1+(i-9)*8] = ( A>>(23-i*2) ) & 0x1;
		Sprachbits[5+(i-9)*8] = ( A>>(22-i*2) ) & 0x1;
	}

	// Bestimme die "Pseudo Random"-Folge ("pr") zum Entscrambeln von Block B
	// Quelle: US-Patent 5,517,511 Spalte 17
	uint32_t pr_feld[24];

	pr_feld[0] = a << 4;
	for (int i=1; i<24; ++i)
	{
		pr_feld[i] = ((173 * pr_feld[i-1]) + 13849)  & 0xFFFF;
	}
	register uint32_t pr = 0;
	for (int i=1; i<24; ++i)
	{
		pr += ( (pr_feld[i] & 0x8000) >> 15 ) << (23-i);
	}

	// Assembler freundlichere Schreibweise des aufwandsreduzierten
	// Golay-(23,12) Encoders
	B = 0;

	if (b & 0x0001) B ^= 3189;
	if (b & 0x0002) B ^= 5279;
	if (b & 0x0004) B ^= 9547;
	if (b & 0x0008) B ^= 18147;
	if (b & 0x0010) B ^= 33203;
	if (b & 0x0020) B ^= 66406;
	if (b & 0x0040) B ^= 132812;
	if (b & 0x0080) B ^= 262637;
	if (b & 0x0100) B ^= 525274;
	if (b & 0x0200) B ^= 1050548;
	if (b & 0x0400) B ^= 2097949;
	if (b & 0x0800) B ^= 4195898;

	// Verscramble B
	B ^= pr;

	// Schreibe das korrigierte Codewort B in Sprachbits[72] wieder zurueck
	Sprachbits[2+5*8] = B & 0x01;
	for (int i=0; i<6; ++i)
	{
		Sprachbits[1+(i+3)*8] = ( B >> (22-i*2) ) & 0x01;
		Sprachbits[5+(i+3)*8] = ( B >> (21-i*2) ) & 0x01;
	}

	for (int i=6; i<11; ++i)
	{
		Sprachbits[2+(i-6)*8] = ( B >> (22-i*2) ) & 0x01;
		Sprachbits[6+(i-6)*8] = ( B >> (21-i*2) ) & 0x01;
	}

	// Schreibe das Codewort C in Sprachbits[72]
	Sprachbits[6+5*8] = ( C >> 24 ) & 0x01;
	for (int i=0; i<3; ++i)
	{
		Sprachbits[2+(i+6)*8] = ( C >> (23-i*2) ) & 0x01;
		Sprachbits[6+(i+6)*8] = ( C >> (22-i*2) ) & 0x01;
	}

	for (int i=3; i<12; ++i)
	{
		Sprachbits[3+(i-3)*8] = ( C >> (23-i*2) ) & 0x01;
		Sprachbits[7+(i-3)*8] = ( C >> (22-i*2) ) & 0x01;
	}
}

void decodiere_AMBEplus2_33_moto(uint8_t* Sprachbits, char* FehlerAnz_A, char* FehlerAnz_B, uint8_t Ausgabeformat, uint8_t* Nettobits)
{
 	// Definiere wichtige Variablen
	register uint32_t A;    	// Golay codiertes Codewort des Blocks a
	register uint16_t a;    	// Die Infobits des Blocks u0

	register uint32_t B;    	// Golay codiertes Codewort des Blocks b
	register uint16_t b;    	// Die Infobits des Blocks u1

	register uint32_t C;    	// ungeschuetzte Bits des Blocks u2 und u3

	uint16_t Syndrom;			// Syndrom ist das Ergebnis einer modulo-Devision
								// des empfangenen Codewortes durch das Generatorpolynom

	register unsigned char paritaet;		// Paritaet

	// Extrahiere das Codewort A unter Beruecksichtigung
	// des Interleavings gemaess Tabelle 2
	A = 0;
	for (int i=0; i<9; ++i){
		A += Sprachbits[  i*8] << (23-i*2);
		A += Sprachbits[4+i*8] << (22-i*2);
	}

	for (int i=9; i<12; ++i){
		A += Sprachbits[1+(i-9)*8] << (23-i*2);
		A += Sprachbits[5+(i-9)*8] << (22-i*2);
	}

	// Extrahiere das Codewort B unter Beruecksichtigung
	// des Interleavings
	B = Sprachbits[2+5*8];
	for (int i=0; i<6; ++i){
		B += Sprachbits[1+(i+3)*8] << (22-i*2);
		B += Sprachbits[5+(i+3)*8] << (21-i*2);
	}

	for (int i=6; i<11; ++i){
		B += Sprachbits[2+(i-6)*8] << (22-i*2);
		B += Sprachbits[6+(i-6)*8] << (21-i*2);
	}

	// Extrahiere die ungeschuetzten Bits aus dem Block C
	// unter Beruecksichtigung des Interleavings
	C = Sprachbits[6+5*8] << 24;
	for (int i=0; i<3; ++i){
		C += Sprachbits[2+(i+6)*8] << (23-i*2);
		C += Sprachbits[6+(i+6)*8] << (22-i*2);
	}

	for (int i=3; i<12; ++i){
		C += Sprachbits[3+(i-3)*8] << (23-i*2);
		C += Sprachbits[7+(i-3)*8] << (22-i*2);
	}

	// Nun starten wir die eigentliche Dekodierung

	// berechne Syndrom des empfangenen Codewortes
	Syndromberechnung(A>>1, &Syndrom);

	// korrigiere das evtl. fehlerhafte Codewort und
	// berechne dabei die Fehleranzahl und die Paritaet
	paritaet     = 0;
	*FehlerAnz_A = 0;
	for (int i=0; i<23; ++i){
		if ( Fehlermuster_Golay_23_12[Syndrom] & (1<<i) ){
			A ^= 1 << (i+1);
			++(*FehlerAnz_A);
		}
		if ( A & (1<<(i+1)) ) paritaet ^= 1;
	}

	// Der Sinn der Paritaetspruefung ist es genau diesen Fall
	// abzufangen!
	// 06.06.2013 Begruendung! Zwei benachbarte Codewoerter im
	// Golay-Coderaum haben grundsaetzlich eine unterschiedliche
	// Paritaet.
	if ( (*FehlerAnz_A == 3) && (paritaet != (A&1)) ) {	
		// Die Korrekturkapazitaet des eingesetzten Golay(23,12)
		// Codes ist in dem Block A uerberschritten und, da der Block B
		// von dem A abhaengt, kann auch Block B nicht decodiert werden.
		// Somit wird die weitere Berechnung abgebrochen und fuer die
		// beiden Bloecke die nicht korrigierbare Anazahl von Fehler
		// angegeben.
		*FehlerAnz_A=4;
		*FehlerAnz_B=3;
		return;
	}

	// Ist man bis hier gekommen, so kann der
	// Paritaetsbit mit korrigiert werden.
	A = ((A>>1)<<1) | paritaet;

	// Schreibe das korrigierte Codewort A in Sprachbits[72] wieder zurueck
	for (int i=0; i<9; ++i){
		Sprachbits[  i*8] = ( A>>(23-i*2) ) & 0x1;
		Sprachbits[4+i*8] = ( A>>(22-i*2) ) & 0x1;
	}

	for (int i=9; i<12; ++i){
		Sprachbits[1+(i-9)*8] = ( A>>(23-i*2) ) & 0x1;
		Sprachbits[5+(i-9)*8] = ( A>>(22-i*2) ) & 0x1;
	}

	// Decodiere Block A
	a = (A >> 12) & 0xfff;  // Das ist natuerlich eine Dummy-Decodierung fuer einen fehlerfreien Empfang.
							// Wenn wir hier angekommen sind, so sind alle Fehler ja korrigiert worden.

	// Bestimme die "Pseudo Random"-Folge ("pr") zum Entscrambeln von Block B
	// Quelle: US-Patent 5,517,511 Spalte 17
	uint32_t pr_feld[24];

	pr_feld[0] = a << 4;
	for (int i=1; i<24; ++i){
		pr_feld[i] = ((173 * pr_feld[i-1]) + 13849)  & 0xFFFF;
	}
	register uint32_t pr = 0;
	for (int i=1; i<24; ++i){
		pr += ( (pr_feld[i] & 0x8000) >> 15 ) << (23-i);
	}

	// Entscramble Block B
	B ^= pr;
	
	// berechne Syndrom des empfangenen Codewortes
	Syndromberechnung(B, &Syndrom);
	
	// korrigiere das evtl. fehlerhafte Codewort
	*FehlerAnz_B = 0;
	for (int i=0; i<23; ++i){
		if (Fehlermuster_Golay_23_12[Syndrom] & (1<<i)){
			B ^= 1 << i;
			++(*FehlerAnz_B);
		}
	}

	// Decodiere Block B
	b = (B >> 11) & 0xfff;  // Das ist natuerlich eine Dummy-Decodierung fuer einen fehlerfreien Empfang.
							// Wenn wir hier angekommen sind, so sind (hoffentlich) alle Fehler korrigiert worden.

	// Verscramble wieder Block B
	B ^= pr;

	// Schreibe das korrigierte Codewort B in Sprachbits[72] wieder zurueck
	Sprachbits[2+5*8] = B & 0x01;
	for (int i=0; i<6; ++i){
		Sprachbits[1+(i+3)*8] = ( B >> (22-i*2) ) & 0x01;
		Sprachbits[5+(i+3)*8] = ( B >> (21-i*2) ) & 0x01;
	}

	for (int i=6; i<11; ++i){
		Sprachbits[2+(i-6)*8] = ( B >> (22-i*2) ) & 0x01;
		Sprachbits[6+(i-6)*8] = ( B >> (21-i*2) ) & 0x01;
	}

	if (Ausgabeformat == FORMAT_DVSI34){
		// Schreibe das Ergebnis in die Nettobits[49] (gemaess Tabele 4)
		// Zunaechst a
		for (int i=0; i<12; ++i){
			Nettobits[i*3] = ( a >> (11-i) ) & 0x01;
		}

		// Jetzt b
		for (int i=0; i<2; ++i){
			Nettobits[(4+i*3)+4*8] = ( b >> (11-i) ) & 0x01;
		}

		for (int i=2; i<6; ++i){
			Nettobits[(1+(i-2)*2)+5*8] = ( b >> (11-i) ) & 0x01;
		}

		for (int i=6; i<12; ++i){
			Nettobits[1+(i-6)*3] = ( b >> (11-i) ) & 0x01;
		}

		// Jetzt C
		for (int i=0; i<8; ++i){
			Nettobits[(3+2*8)+i*3] = ( C >> (24-i) ) & 0x01;
		}

		for (int i=8; i<11; ++i){
			Nettobits[(2+5*8)+(i-8)*2] = ( C >> (24-i) ) & 0x01;
		}

		Nettobits[6*8] = ( C >> (24-11) ) & 0x01;

		for (int i=12; i<25; ++i){
			Nettobits[2+(i-12)*3] = ( C >> (24-i) ) & 0x01;
		}
	} else {	// Ausgabeformat == FORMAT_MOTOTR
		// Schreibe das Ergebnis ohne den DVSI-Interleaving,
		// so wie es vereinfachterweise Motorola macht.
		
		// Zunaechst a
		for (int i=0; i<12; ++i){
			Nettobits[   i] = ( a >> (11-i) ) & 0x01;
		}

		// Jetzt b
		for (int i=0; i<12; ++i){
			Nettobits[12+i] = ( b >> (11-i) ) & 0x01;
		}

		// Jetzt C
		for (int i=0; i<25; ++i){
			Nettobits[24+i] = ( C >> (24-i) ) & 0x01;
		}
	}
}

void ambe_init(void)
{
    init_Golay_23_12();
}

/* 49 Bit Motorola-Nutzdaten -> 72 Bit DMR-Codewort */
void ambe_encode_49to72(const uint8_t *net49, uint8_t *out72)
{
    uint8_t bits[49];
    memcpy(bits, net49, 49);
    codiere_AMBEplus2_33(out72, FORMAT_MOTOTR, bits);
}

/* 72 Bit DMR-Codewort -> 49 Bit Motorola-Nutzdaten */
void ambe_decode_72to49(const uint8_t *in72, uint8_t *net49, int *err_a, int *err_b)
{
    uint8_t bits[72];
    char ea = 0, eb = 0;
    memcpy(bits, in72, 72);
    decodiere_AMBEplus2_33_moto(bits, &ea, &eb, FORMAT_MOTOTR, net49);
    if (err_a) *err_a = ea;
    if (err_b) *err_b = eb;
}


/* Wie oben, aber mit waehlbarer Bitordnung: 0 = DVSI34 (D-Star),
 * 1 = MOTOTR (DMR). */
void ambe_encode_fmt(const uint8_t *net49, uint8_t *out72, int mototr)
{
    uint8_t bits[49];
    memcpy(bits, net49, 49);
    codiere_AMBEplus2_33(out72, mototr ? FORMAT_MOTOTR : FORMAT_DVSI34, bits);
}

void ambe_decode_fmt(const uint8_t *in72, uint8_t *net49, int mototr,
                     int *err_a, int *err_b)
{
    uint8_t bits[72];
    char ea = 0, eb = 0;
    memcpy(bits, in72, 72);
    decodiere_AMBEplus2_33_moto(bits, &ea, &eb, mototr ? FORMAT_MOTOTR : FORMAT_DVSI34,
                                net49);
    if (err_a) *err_a = ea;
    if (err_b) *err_b = eb;
}
