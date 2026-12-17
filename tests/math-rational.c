#include "rational.h"
#include <stdio.h>
#include <string.h>

static MathProgram program;
static int failed;
static void check(const char *source,char *var,char *second,const char *expected){
    char *bindings[]={var,second};char result[64]={0};
    int ok=math_compile(&program,source) && math_run(&program,second?2:var?1:0,bindings,result);
    if((expected && (!ok || strcmp(expected,result))) ||
       (!expected && (ok || !program.error || *result))){
        fprintf(stderr,"%s: expected %s, got %s\n",source,expected?expected:"abstention",ok?result:program.error);
        failed++;
    }
}
#define TEST(expr,want) check(expr,NULL,NULL,want)
int main(void){
    TEST("$1/100$","1/100");
    TEST("$0=0+0$","true");
    TEST("$3^2+4^2=5^2$","true");
    TEST("$3^2+4^2=6^2$","false");
    TEST("\\begin{equation}\\label{eq:sum_2}\n3^2+4^2=5^2\n\\end{equation}","true");
    TEST("\\begin{equation*}1+2=4\\label{end}\\end{equation*}","false");
    TEST("\\begin{displaymath}\\frac12+1\\end{displaymath}","3/2");
    check("\\begin{math}x^2\\end{math}","x=-1/3",NULL,"1/9");
    TEST("\\begin{equation}1+2\\end{equation*}",NULL);
    TEST("\\begin{align}1&=1\\\\1&=2\\end{align}",NULL);
    TEST("\\begin{equation}1\\label{\\input{file}}\\end{equation}",NULL);
    TEST("\\begin{equation}1\\label{}\\end{equation}",NULL);
    TEST("\\begin{equation}\\label{x}1\\label{y}\\end{equation}",NULL);
    TEST("\\begin{equation}1\\end{equation}2",NULL);
    TEST("\\[\\sqrt{\\frac{81}{16}}\\]","9/4");
    TEST("\\(\\frac12+\\dfrac{1}{3}-\\tfrac{1}{6}\\)","2/3");
    TEST("$-2^2$","-4");
    TEST("$(-2)^{-3}$","-1/8");
    TEST("$2^{3^2}$","512");
    TEST("$1.25\\cdot 4\\times 2\\div5$","2");
    TEST("$$0.3-0.2=.1$$","true");
    TEST("$\\left(2+3\\right)\\ge 4$","true");
    TEST("$-1<0$","true");TEST("$3\\ne 3$","false");
    TEST("$9223372036854775807/9223372036854775807$","1");
    TEST("$9223372036854775807+1$",NULL);TEST("$9223372036854775808$",NULL);
    TEST("$2^{63}$",NULL);TEST("$\\sqrt{2}$",NULL);TEST("$\\sqrt{-4}$",NULL);
    TEST("$0^0$",NULL);TEST("$0^{-1}$",NULL);TEST("$1/0$",NULL);
    TEST("$2^12$",NULL);TEST("$2^2^2$",NULL);TEST("$3^{1/2}$",NULL);
    TEST("$\\frac{2}$",NULL);TEST("$1=2=3$",NULL);TEST("$1$ trailing",NULL);
    TEST("$\\input{source}$",NULL);TEST("$\\fracxyz{1}{2}$",NULL);TEST("$1\\sum$",NULL);
    TEST("$1/(2q)$",NULL);TEST("$0.1.2$",NULL);TEST("$1+$",NULL);TEST("",NULL);
    check("$1/(2q)$","q=3",NULL,"1/6");
    check("$1/(2q)$","q=3/2",NULL,"1/3");
    check("$1/(2q)$","q=0",NULL,NULL);
    check("$1/2q$","q=3",NULL,NULL);
    check("$q$","q=-1/2","q=3",NULL);
    check("$q$","q=1/0",NULL,NULL);
    check("$q$","q=2junk",NULL,NULL);
    check("$x+y$","x=2/5","y=-1/3","1/15");
    check("$x$","x=1","y=0",NULL);
    char deep[2*MATH_DEPTH+5]="$";
    for(int i=0;i<MATH_DEPTH+1;i++)strcat(deep,"(");
    strcat(deep,"1");
    for(int i=0;i<MATH_DEPTH+1;i++)strcat(deep,")");
    strcat(deep,"$");TEST(deep,NULL);
    return failed?1:0;
}
