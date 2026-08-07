#pragma once

double strtod(const char *nptr, char **endptr);
double fabs(double x);
double floor(double x);
double ceil(double x);
double pow(double x, double y);
double sqrt(double x);
#define HUGE_VAL (1.0/0.0)
#define NAN (0.0/0.0)
#define INFINITY (1.0/0.0)
