/* Linux guest only. Exercise the installed executable, never link PanGu into
 * this observer. Keep model responses and terminal output out of serial logs. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static pid_t child;
static int fd, slave;
static struct termios before;
static char data[2<<20], proof[48];
static size_t used, total;
static double start, ready, idle_cpu, echo, first, work, elapsed;
static long peak, reopen_peak, idle_rss;
static long resident_kib(void) {
  char path[64];
  snprintf(path,sizeof path,"/proc/%d/statm",child);
  FILE *f=fopen(path,"r");
  long pages=0;
  if(f) {
    if(fscanf(f,"%*s %ld",&pages)!=1) pages=0;
    fclose(f);
  }
  return pages*(sysconf(_SC_PAGESIZE)/1024);
}
static int live, tui, many, stream, sqlite;
static const char *kind, *session="session";
static const char *ask="Use the read tool exactly once to read fixture.txt. Reply only with its content.";
static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC,&t);
  return t.tv_sec*1000.+t.tv_nsec/1e6;
}
static void fail(int line) {
  if(child>0) { kill(child,SIGKILL); waitpid(child,NULL,0); }
  printf("FAIL %s line=%d errno=%d bytes=%zu\n",kind,line,errno,total);
  exit(1);
}
#define CHECK(x) do { if(!(x)) fail(__LINE__); } while(0)
static void send_text(const char *s) {
  CHECK(write(fd,s,strlen(s))==(ssize_t)strlen(s));
}
/* Optional whole-device counters. Keep the scored path free of extra I/O. */
static const char *block_stat;
struct disk_io { long long reads, sectors, ms; };
static struct disk_io startup_io, echo_io;
static long startup_user, startup_system, startup_major, startup_minor;
static void block_sample(struct disk_io *out, int sign) {
  long long n, merged, blocks, ms;
  FILE *f=fopen(block_stat,"r");
  CHECK(f && fscanf(f,"%lld %lld %lld %lld",&n,&merged,&blocks,&ms)==4);
  fclose(f);
  out->reads+=sign*n;
  out->sectors+=sign*blocks;
  out->ms+=sign*ms;
}
static long ticks(int initial) {
  char path[64], buf[1024];
  snprintf(path,sizeof path,"/proc/%d/stat",child);
  FILE *f=fopen(path,"r");
  CHECK(f && fgets(buf,sizeof buf,f)); fclose(f);
  char *p=strrchr(buf,')');
  CHECK(p);
  p=strtok(p+1," ");
  for(int i=3;i<14;i++) {
    CHECK(p);
    if(initial && i==10) startup_minor=atol(p);
    if(initial && i==12) startup_major=atol(p);
    p=strtok(NULL," ");
  }
  CHECK(p);
  long u=atol(p);
  p=strtok(NULL," ");
  CHECK(p);
  if(initial) { startup_user=u; startup_system=atol(p); }
  return u+atol(p);
}
static void spawn(char **args,int interactive,int profile) {
  int out[2], in[2];
  used=0; data[0]=0;
  if(interactive) {
    struct winsize ws={.ws_row=32,.ws_col=100};
    CHECK(!openpty(&fd,&slave,NULL,NULL,&ws) && !tcgetattr(slave,&before));
  } else {
    CHECK(!pipe(out) && !pipe(in));
    fd=out[0];
    if(profile) CHECK(write(in[1],"\n\n",2)==2);
    close(in[1]);
  }
  start=now();
  child=fork();
  CHECK(child>=0);
  if(!child) {
    if(interactive) {
      if(setsid()<0 || ioctl(slave,TIOCSCTTY,0)<0) _exit(125);
    }
    close(fd);
    if(dup2(interactive?slave:in[0],0)<0 || dup2(interactive?slave:out[1],1)<0 ||
       dup2(1,2)<0) _exit(126);
    if(interactive) close(slave);
    else {close(in[0]);close(out[1]);}
    execv(args[0],args); _exit(127);
  }
  if(!interactive) {close(out[1]);close(in[0]);}
}
static int read_more(int ms) {
  struct pollfd pollfd={fd,POLLIN,0};
  int n=poll(&pollfd,1,ms);
  CHECK(n>=0 || errno==EINTR);
  if(n<=0) return 1;
  if(used>sizeof data-65537) {
    CHECK(tui);
    memmove(data,data+used-8192,8192);
    used=8192;
  }
  ssize_t r=read(fd,data+used,sizeof data-used-1);
  if(r<=0) return 0;
  total+=r; used+=r; data[used]=0;
  return 1;
}
static void until(const char *marker) {
  double deadline=now()+180000;
  char *hit;
  while(!(hit=memmem(data,used,marker,strlen(marker)))) {
    int status;
    if (waitpid(child,&status,WNOHANG)==child) { child=0; fail(__LINE__); }
    CHECK(now()<deadline && read_more(100));
  }
  size_t len=(hit-data)+strlen(marker);
  memmove(data,data+len,used-len); used-=len; data[used]=0;
}
static long finish(int interactive) {
  int status=0;
  struct rusage ru;
  double deadline=now()+(interactive?5000:600000);
  for(;;) {
    CHECK(now()<deadline);
    pid_t p=wait4(child,&status,WNOHANG,&ru);
    CHECK(p>=0);
    if(p) break;
    read_more(10);
  }
  child=0;
  while(1) {
    struct pollfd p={fd,POLLIN,0};
    if(poll(&p,1,0)<=0 || !read_more(0)) break;
  }
  if(interactive) {
    /* Closing the PTY master hangs up the slave and makes tcgetattr fail. */
    struct termios after={0};
    CHECK(!tcgetattr(slave,&after) && before.c_iflag==after.c_iflag &&
      before.c_oflag==after.c_oflag && before.c_lflag==after.c_lflag &&
      before.c_cflag==after.c_cflag && cfgetispeed(&before)==cfgetispeed(&after) &&
      cfgetospeed(&before)==cfgetospeed(&after) && !memcmp(before.c_cc,after.c_cc,NCCS));
    close(slave);
  }
  close(fd);
  if(status) printf("EXIT %d\n",status);
  CHECK(!status && ru.ru_maxrss>0);
  return ru.ru_maxrss;
}
static void profile(void) {
  int count=!strcmp(kind,"memory")?2000:64;
  char turns[16],expected[128];
  snprintf(turns,sizeof turns,"%d",count);
  char *args[]={"/usr/bin/board-agent",(char*)kind,".","1",turns,"16","64",NULL};
  spawn(args,0,1);
  peak=finish(0);
  elapsed=now()-start;
  snprintf(expected,sizeof expected,"{\"messages\":%d,\"bytes\":%d,\"events\":%d}",
           2*count,1031*count,23*count);
  CHECK(strstr(data,expected));
}
static void fixture(void) {
  FILE *f=fopen("fixture.txt","w");
  CHECK(f);
  unsigned char random[12];
  int r=open("/dev/urandom",O_RDONLY);
  CHECK(r>=0 && read(r,random,sizeof random)==sizeof random); close(r);
  strcpy(proof,"PANGU_");
  for(int i=0;i<12;i++) sprintf(proof+6+2*i,"%02X",random[i]);
  fprintf(f,"%s\n",proof); fclose(f);
  CHECK(!mkdir("agent",0700));
  f=fopen("agent/settings.json","w"); CHECK(f);
  fputs("{\"defaultTools\":[\"read\"]}",f); fclose(f);
}
static void credentials(void) {
  struct termios t,old;
  CHECK(!tcgetattr(0,&old)); t=old; t.c_lflag&=~ECHO;
  CHECK(!tcsetattr(0,TCSAFLUSH,&t));
  char key[512];
  puts("KEY_READY"); fflush(stdout);
  CHECK(fgets(key,sizeof key,stdin));
  CHECK(!tcsetattr(0,TCSANOW,&old));
  key[strcspn(key,"\r\n")]=0;
  CHECK(*key && !setenv("DEEPSEEK_API_KEY",key,1));
  memset(key,0,sizeof key);
  setenv("PANGU_MODEL","deepseek-flash",1);
}
static void product(const char *port) {
  fixture();
  if(live) credentials();
  else {
    char url[128];
    snprintf(url,sizeof url,"http://10.0.2.2:%s/%s/v1/chat/completions",port,kind);
    setenv("PANGU_DEEPSEEK_ENDPOINT",url,1);
    setenv("DEEPSEEK_API_KEY","fixture",1);
  }
  char *args[150]={"/usr/bin/pangu","create",(char*)session,"--agent-dir","agent","--cwd","."};
  int n=7;
  if(sqlite) args[n++]="--sqlite";
  if(tui) args[n++]="--tui";
  else for(int i=0;i<(many?64:1);i++) {
    args[n++]="--prompt";
    args[n++]=live?(char*)ask:many?"history":"C06 fixed input";
  }
  if(block_stat) block_sample(&startup_io,-1);
  spawn(args,tui,0);
  if(tui) {
    until("Current leaf:"); ready=now()-start;
    if(block_stat) block_sample(&startup_io,1);
    idle_rss=resident_kib(); CHECK(idle_rss>0);
    long cpu=ticks(1); usleep(500000);
    idle_cpu=(ticks(0)-cpu)*1000./sysconf(_SC_CLK_TCK);
    for(int i=0;i<(many?64:1);i++) {
      if(block_stat) block_sample(&echo_io,-1);
      double a=now();
      const char *prompt=live?ask:many?"history":"C06 fixed input";
      send_text(prompt);
      if(!live && !many) { until(prompt); echo=now()-a; }
      if(block_stat) block_sample(&echo_io,1);
      double b=now();
      send_text("\r");
      if(stream) {until("part-000"); first=now()-b; until("part-063");}
      else if(many) {
        char mark[32]; snprintf(mark,sizeof mark,"END%03d",i);
        until(mark);
      } else if(live) {
        char reply[80];
        snprintf(reply,sizeof reply,"Assistant: %s",proof);
        until("Tool finished: read");
        until(reply);
      } else until("streaming reply");
      until("Tokens:");
      work+=now()-b;
    }
    send_text("/quit\r");
  }
  peak=finish(tui); elapsed=now()-start;
  size_t original_bytes=total;
  char *open_args[]={"/usr/bin/pangu","open",(char*)session,"--agent-dir","agent",
                     sqlite?"--sqlite":NULL,NULL};
  spawn(open_args,0,0);
  reopen_peak=finish(0);
  total=original_bytes;
  if(!many) {
    char *call=strstr(data,"[tool read]");
    char *result=call?strstr(call,"tool: "):NULL;
    char *text=result?strstr(result,proof):NULL;
    char *answer=text?strstr(text,"assistant: "):NULL;
    CHECK(call && result && text && answer);
    if(live) CHECK(strstr(answer,proof) && !strstr(data,getenv("DEEPSEEK_API_KEY")));
    else if(stream) {
      char line[65];
      answer+=strlen("assistant: ");
      for(int i=0;i<64;i++) {
        snprintf(line,65,"part-%03d ",i); memset(line+9,'x',54); line[63]='\n';
        CHECK(!strncmp(answer,line,64)); answer+=64;
      }
    } else CHECK(strstr(answer,"fixture streaming reply"));
  } else {
    char *p=data;
    for(int i=0;i<64;i++) {
      p=strstr(p,"assistant: "); CHECK(p); p+=11;
      for(int j=0;j<16;j++) {
        char piece[65];
        snprintf(piece,sizeof piece,"r%03d-%02d-",i,j);
        memset(piece+8,'x',56);
        if(j==15) snprintf(piece+58,7,"END%03d",i);
        CHECK(!strncmp(p,piece,64)); p+=64;
      }
    }
    CHECK(!strstr(p,"assistant: "));
  }
}
int main(int argc,char **argv) {
  if(argc!=3 && argc!=4) return 2;
  if(argc==4) {
    if(!strstr(argv[1],"tui")) return 2;
    if(!strcmp(argv[3],"arm32")) block_stat="/sys/block/mmcblk0/stat";
    else if(!strcmp(argv[3],"arm64")) block_stat="/sys/block/vda/stat";
    else return 2;
  }
  kind=argv[1]; live=strstr(kind,"live")!=NULL; tui=strstr(kind,"tui")!=NULL;
  many=strstr(kind,"long")!=NULL; stream=!strcmp(kind,"stream-tui");
  sqlite=strstr(kind,"sql")!=NULL;
  CHECK(!mkdir(kind,0700) && !chdir(kind));
  setenv("TERM","xterm-256color",1);
  if(!strcmp(kind,"memory") || !strncmp(kind,"jsonl",5) || !strncmp(kind,"sqlite",6)) profile();
  else if(!strcmp(kind,"startup-cli")) {
    char *args[]={"/usr/bin/pangu","create","empty","--agent-dir","agent",NULL};
    spawn(args,0,0);
    peak=finish(0);
    elapsed=now()-start;
  } else product(argv[2]);
  if(block_stat) {
    printf("METRIC {\"startup_io\":{\"reads\":%lld,\"sectors\":%lld,\"read_ms\":%lld,"
           "\"user_ticks\":%ld,\"sys_ticks\":%ld,\"hz\":%ld,\"majflt\":%ld,\"minflt\":%ld},",
           startup_io.reads,startup_io.sectors,startup_io.ms,startup_user,startup_system,sysconf(_SC_CLK_TCK),
           startup_major,startup_minor);
    printf("\"echo_io\":{\"reads\":%lld,\"sectors\":%lld,\"read_ms\":%lld},",
           echo_io.reads,echo_io.sectors,echo_io.ms);
  } else printf("METRIC {");
  printf("\"case\":\"%s\",\"peak_kib\":%ld,\"reopen_kib\":%ld,"
         "\"idle_rss_kib\":%ld,\"startup_ms\":%.3f,\"idle_cpu_ms\":%.3f,\"echo_ms\":%.3f,"
         "\"first_ms\":%.3f,\"work_ms\":%.3f,\"elapsed_ms\":%.3f,\"output_bytes\":%zu}\n",
         kind,peak,reopen_peak,idle_rss,ready,idle_cpu,echo,first,work,elapsed,total);
  return 0;
}
