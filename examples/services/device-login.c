/* Interactive OAuth device login. Do not send verification details to redirected logs. */
#include <pangu/services/model.h>
#include <pangu/services/oauth.h>
#include <pangu/services/resources.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <uv.h>

static volatile sig_atomic_t cancelled;
static void interrupt(int sig) { (void)sig; cancelled=1; }
static pangu_status poll_login(void *ctx) {
  (void)ctx;
  return cancelled ? PANGU_CANCELLED : PANGU_OK;
}
static pangu_status display(void *ctx,pangu_slice url,pangu_slice code,uint64_t interval,uint64_t ttl) {
  (void)ctx; (void)interval; (void)ttl;
  if (cancelled || uv_guess_handle(2)!=UV_TTY) return PANGU_CANCELLED;
  fprintf(stderr,"Open %.*s\nEnter the code %.*s only if you requested this login.\n",
          (int)url.len,url.data,(int)code.len,code.data);
  return PANGU_OK;
}
static pangu_status browser_url(void *ctx,pangu_slice url) {
  (void)ctx;
  if (cancelled || uv_guess_handle(2)!=UV_TTY) return PANGU_CANCELLED;
  fprintf(stderr,"Open %.*s in your browser. Return here after authorization.\n",(int)url.len,url.data);
  return PANGU_OK;
}
int main(int argc,char **argv) {
  int browser=(argc==4 || argc==5) && !strcmp(argv[3],"browser");
  int copilot=(argc==4 || (argc==5 && !strcmp(argv[4],"--enable-policy"))) &&
              !strcmp(argv[2],"github-copilot") && !browser;
  if ((!browser && !copilot && argc!=3) || uv_guess_handle(2)!=UV_TTY) {
    fprintf(stderr,"Run in a terminal: %s AGENT_DIR openai-codex|kimi-coding|meta|github-copilot|xai\nOr use AGENT_DIR github-copilot DOMAIN --enable-policy (flag optional, empty DOMAIN for public GitHub)\nOr use AGENT_DIR openai-codex|anthropic|openrouter|openai browser [INSTALLATION_UUID]\n",argv[0]);
    return 2;
  }
  signal(SIGINT,interrupt);
  pg_host *host=NULL;
  pg_scope *scope=NULL;
  pg_lease *lease=NULL;
  pg_resources_config cfg={.user_directory=argv[1],.cwd=argv[1]};
  pangu_status status=PANGU_INVALID;
  if (!pg_host_create(&host) &&
      !pg_plugin_install(pg_host_root(host),&pg_resources_plugin,&cfg,sizeof(cfg),&scope) &&
      !pg_plugin_install(pg_host_root(host),&pg_model_catalog_plugin,NULL,0,&scope) &&
      !pg_service_acquire(pg_host_root(host),browser ? PG_NAME(PG_BROWSER_LOGIN_SERVICE) :
                          copilot ? PG_NAME(PG_COPILOT_DEVICE_SERVICE) : PG_NAME(PG_DEVICE_LOGIN_SERVICE),1,&lease)) {
    if (browser) {
      const pg_browser_login_service *api=pg_lease_table(lease);
      pg_browser_login_request request={.provider={argv[2],strlen(argv[2])},.notify=browser_url,.poll=poll_login};
      if (argc==5) request.device_id=(pangu_slice){argv[4],strlen(argv[4])};
      status=api->login(pg_lease_context(lease),&request);
    } else {
      pg_device_login_request request={.provider={argv[2],strlen(argv[2])},.notify=display,.poll=poll_login};
      if (copilot) {
        const pg_copilot_device_service *api=pg_lease_table(lease);
        status=api->login(pg_lease_context(lease),&request,(pangu_slice){argv[3],strlen(argv[3])},argc==5);
      } else {
        const pg_device_login_service *api=pg_lease_table(lease);
        status=api->login(pg_lease_context(lease),&request);
      }
    }
    pg_lease_release(lease);
  }
  if (host) pg_host_destroy(host);
  fputs(!status ? "Login saved.\n" : status==PANGU_CANCELLED ? "Cancelled.\n" : "Login failed.\n",stderr);
  return status==PANGU_CANCELLED ? 130 : status ? 1 : 0;
}
