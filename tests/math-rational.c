#include "rational.h"
#include <stdio.h>
#include <string.h>

static MathProgram program;
static int failed;
static void check(const char *source,char *var,char *second,const char *expected){
    char *bindings[]={var,second};char result[MATH_RESULT]={0};
    int ok=math_compile(&program,source) && math_run(&program,second?2:var?1:0,bindings,result);
    if((expected && (!ok || strcmp(expected,result))) ||
       (!expected && (ok || !program.error || *result))){
        fprintf(stderr,"%s: expected %s, got %s\n",source,expected?expected:"abstention",ok?result:program.error);
        failed++;
    }
}
#define TEST(expr,want) check(expr,NULL,NULL,want)
int main(void){
    char value[MATH_RESULT];
    if(math_compile(&program,"6 * (4 + 3)")) {fputs("stored formula lost delimiter requirement\n",stderr);failed++;}
    if(!math_compile_expression(&program,"6 * (4 + 3)") ||
       !math_run(&program,0,NULL,value) || strcmp(value,"42")) {fputs("wrong bare expression result\n",stderr);failed++;}
    if(math_compile_expression(&program,"6 * (4 + 3) extra")) {fputs("accepted unconsumed words\n",stderr);failed++;}
    if(math_compile_expression(&program,"6 * (4 + 3)$")) {fputs("accepted unmatched delimiter\n",stderr);failed++;}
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
    TEST("$2^{63}$",NULL);TEST("$\\sqrt{2}$","sqrt(2)");TEST("$\\sqrt{-4}$",NULL);
    TEST("$1+1/\\sqrt2$","1+1/2*sqrt(2)");
    TEST("$\\sqrt{8}-2*\\sqrt{2}$","0");
    TEST("$\\sqrt{1/8}$","1/4*sqrt(2)");
    TEST("$\\sqrt{12/25}$","2/5*sqrt(3)");
    TEST("$1/(1-\\sqrt2)$","-1-sqrt(2)");
    TEST("$(1+\\sqrt2)^2$","3+2*sqrt(2)");
    TEST("$\\sqrt{2}^{-2}$","1/2");
    TEST("$\\sqrt{2}*\\sqrt{8}=4$","true");
    TEST("$1-\\sqrt2<0$","true");
    TEST("$\\sqrt2>3/2$","false");
    TEST("$-\\sqrt2>-3/2$","true");
    TEST("$\\sqrt{2}-\\sqrt{2}=0$","true");
    TEST("$1/(\\sqrt{8}-2*\\sqrt{2})$",NULL);
    TEST("$\\sqrt{2}+\\sqrt{3}$",NULL);
    TEST("$\\sqrt{\\sqrt{3}}$",NULL);
    TEST("$\\sqrt{4294967297}$",NULL);
    TEST("$\\sqrt{1000000000000}$","1000000");
    TEST("$\\sqrt[3]{8}$",NULL);
    check("$\\sqrt{x}$","x=1/2",NULL,"1/2*sqrt(2)");
    check("$x_i+x_{12}-x_i$","x_i=2","x_{12}=1/3","1/3");
    check("$x_i-x_{i}$","x_i=1","x_{i}=3","-2");
    check("$x_i$","x=1","i=2",NULL);
    check("$x_{i+1}$","x_{i+1}=1",NULL,NULL);
    check("$x_{1$","x_1=1",NULL,NULL);
    check("$x_1^2$","x_1=-2",NULL,"4");
    check("$\\frac{x_1}{x_2}$","x_2=5","x_1=2","2/5");
    check("$\\sqrt x_i$","x_i=2",NULL,NULL);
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
