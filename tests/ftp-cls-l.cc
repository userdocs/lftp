#include <config.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "CmdExec.h"
#include "private-home.h"

char *program_name;

int main(int argc,char **argv)
{
   private_home(argv);
   const char *live = getenv("LFTP_RUN_LIVE_NET_TESTS");
   if(!live || strcmp(live, "1") != 0)
      return 77;

   program_name=argv[0];
   JobRef<CmdExec> exec(new CmdExec(0,0));
   exec->FeedCmd("set ftp:use-stat-for-list yes;set ftp:sync no;");
   exec->FeedCmd("open -d ftp://mirror.yandex.ru/\n");
   exec->FeedCmd("cls -l\n");
   exec->WaitDone();
   return exec->ExitCode();
}
