/* Samsung Smart TV (Orsay) browser: the TV's WidgetEngine reaches its EMPs (Screen, TV, AppCommon,
 * ...) through sef::CSefPluginWrapper (libSefClient.so), a Thrift client of a broker inside exeDSP,
 * which is not there. Preloaded, this library answers every EMP itself: Open and Close succeed
 * and Execute answers "true" (WidgetEngine takes anything but "false" as done). Each call is
 * written to stderr. The strings are GCC 4.4's std::string: a pointer to the characters. */
#include <stdio.h>
extern void _ZNSsC1EPKcRKSaIcE(void *self, const char *s, const void *alloc);
static const char *str(const void *s) { return s ? *(const char *const *)s : ""; }
static const char *emp_name = "";

/* bool Open(std::string emp, std::string version, std::string credential): by-value strings come by reference */
int _ZN3sef17CSefPluginWrapper4OpenESsSsSs(void *self, const void *emp, const void *ver, const void *cred) {
    (void)self; (void)ver; (void)cred;
    emp_name = str(emp);
    fprintf(stderr, "sef: Open %s EMP\n", emp_name);
    return 1;
}
int _ZN3sef17CSefPluginWrapper5CloseEv(void *self) { (void)self; return 1; }

/* std::string Execute(std::string cmd, 4 more): the result is built in the caller's slot (r0) */
void _ZN3sef17CSefPluginWrapper7ExecuteESsSsSsSsSs(void *ret, void *self, const void *cmd, const void *a1,
                                                  const void *a2, const void *a3, const void *a4) {
    (void)self;
    char al = 0;
    fprintf(stderr, "sef: %s %s(%s, %s, %s, %s)\n", emp_name, str(cmd), str(a1), str(a2), str(a3), str(a4));
    _ZNSsC1EPKcRKSaIcE(ret, "true", &al);
}
void _ZN3sef17CSefPluginWrapper7ExecuteESsSsSsSsSsSsSsSsSsSsSs(void *ret, void *self, const void *cmd, const void *a1,
                                                               const void *a2, const void *a3, const void *a4,
                                                               const void *a5, const void *a6, const void *a7,
                                                               const void *a8, const void *a9, const void *a10) {
    (void)self; (void)a5; (void)a6; (void)a7; (void)a8; (void)a9; (void)a10;
    char al = 0;
    fprintf(stderr, "sef: %s %s(%s, %s, %s, %s, ...)\n", emp_name, str(cmd), str(a1), str(a2), str(a3), str(a4));
    _ZNSsC1EPKcRKSaIcE(ret, "true", &al);
}
