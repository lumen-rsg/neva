//
// libsilt — Character classification (ctype)
//

#include "libsilt.h"

// Lookup table: bit flags for each character
// Bit 0: upper  Bit 1: lower  Bit 2: alpha  Bit 3: digit
// Bit 4: xdigit Bit 5: space  Bit 6: print  Bit 7: alnum
static const unsigned char ctype_table[256] = {
    ['A']=0x1D, ['B']=0x1D, ['C']=0x1D, ['D']=0x1D, ['E']=0x1D, ['F']=0x1D,
    ['G']=0x0D, ['H']=0x0D, ['I']=0x0D, ['J']=0x0D, ['K']=0x0D, ['L']=0x0D,
    ['M']=0x0D, ['N']=0x0D, ['O']=0x0D, ['P']=0x0D, ['Q']=0x0D, ['R']=0x0D,
    ['S']=0x0D, ['T']=0x0D, ['U']=0x0D, ['V']=0x0D, ['W']=0x0D, ['X']=0x0D,
    ['Y']=0x0D, ['Z']=0x0D,
    ['a']=0x2D, ['b']=0x2D, ['c']=0x2D, ['d']=0x2D, ['e']=0x2D, ['f']=0x2D,
    ['g']=0x0D, ['h']=0x0D, ['i']=0x0D, ['j']=0x0D, ['k']=0x0D, ['l']=0x0D,
    ['m']=0x0D, ['n']=0x0D, ['o']=0x0D, ['p']=0x0D, ['q']=0x0D, ['r']=0x0D,
    ['s']=0x0D, ['t']=0x0D, ['u']=0x0D, ['v']=0x0D, ['w']=0x0D, ['x']=0x0D,
    ['y']=0x0D, ['z']=0x0D,
    ['0']=0xD8, ['1']=0xC8, ['2']=0xC8, ['3']=0xC8, ['4']=0xC8,
    ['5']=0xC8, ['6']=0xC8, ['7']=0xC8, ['8']=0xC8, ['9']=0xC8,
    [' ']=0x60, ['\t']=0x20, ['\n']=0x20, ['\r']=0x20, ['\f']=0x20, ['\v']=0x20,
    ['!']=0x40, ['"']=0x40, ['#']=0x40, ['$']=0x40, ['%']=0x40, ['&']=0x40,
    ['\'']=0x40,['(']=0x40, [')']=0x40, ['*']=0x40, ['+']=0x40, [',']=0x40,
    ['-']=0x40, ['.']=0x40, ['/']=0x40, [':']=0x40, [';']=0x40, ['<']=0x40,
    ['=']=0x40, ['>']=0x40, ['?']=0x40, ['@']=0x40, ['[']=0x40, ['\\']=0x40,
    [']']=0x40, ['^']=0x40, ['_']=0x40, ['`']=0x40, ['{']=0x40, ['|']=0x40,
    ['}']=0x40, ['~']=0x40,
};

#define CT_UP    0x01
#define CT_LO    0x02
#define CT_ALPHA 0x04
#define CT_DIGIT 0x08
#define CT_XDIGIT 0x10
#define CT_SPACE 0x20
#define CT_PRINT 0x40
#define CT_ALNUM 0x80

int isalpha(int c)  { return (ctype_table[(unsigned char)c] & CT_ALPHA)  != 0; }
int isdigit(int c)  { return (ctype_table[(unsigned char)c] & CT_DIGIT)  != 0; }
int isalnum(int c)  { return (ctype_table[(unsigned char)c] & CT_ALNUM)  != 0; }
int isspace(int c)  { return (ctype_table[(unsigned char)c] & CT_SPACE)  != 0; }
int isupper(int c)  { return (ctype_table[(unsigned char)c] & CT_UP)     != 0; }
int islower(int c)  { return (ctype_table[(unsigned char)c] & CT_LO)     != 0; }
int isprint(int c)  { return (ctype_table[(unsigned char)c] & CT_PRINT)  != 0; }
int isxdigit(int c) { return (ctype_table[(unsigned char)c] & CT_XDIGIT) != 0; }

int toupper(int c) {
    return (c >= 'a' && c <= 'z') ? c - 'a' + 'A' : c;
}

int tolower(int c) {
    return (c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c;
}
