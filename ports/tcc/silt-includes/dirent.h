#pragma once
// No dirent on Silt
struct dirent { char d_name[256]; };
typedef unsigned long DIR;
