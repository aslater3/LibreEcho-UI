/* #505: real native frames and nonblocking timer IPC, private paths only. */
#define _POSIX_C_SOURCE 200809L
#define main esphomed_main
#include "../src/adapter/esphomed.c"
#undef main
#include <assert.h>

static int listener, peer = -1, voice_peer;
static unsigned dismisses;
static char timer_path[108], status_path[256], missing[256];
static const char *reply = "{\"v\":1,\"id\":1,\"ok\":true,\"data\":{\"dismissed\":1}}\n";
static void init(const char *dir)
{
 memset(&S,0,sizeof S);S.owner=0;S.now=1000;S.turn=2;S.pipeline=1;S.voice_open=1;S.turn_limit=120000;S.turn_deadline=121000;
 for(unsigned i=0;i<CLIENTS;i++)S.clients[i].fd=-1;
 for(unsigned i=0;i<JOBS;i++)S.jobs[i].fd=-1;
 S.wake.fd=S.mic.fd=S.timer_cleanup.fd=-1;S.mdns_fd=-1;esp_playback_init(&S.playback);
 snprintf(timer_path,sizeof timer_path,"%s/timer.sock",dir);snprintf(status_path,sizeof status_path,"%s/status.json",dir);snprintf(missing,sizeof missing,"%s/absent.sock",dir);
 S.timer_path=timer_path;S.status_path=status_path;S.audio_path=S.radio_path=S.led_path=S.wake_path=missing;
 struct sockaddr_un a;memset(&a,0,sizeof a);a.sun_family=AF_UNIX;memcpy(a.sun_path,timer_path,strlen(timer_path)+1);
 listener=socket(AF_UNIX,SOCK_STREAM|SOCK_NONBLOCK,0);assert(listener>=0);assert(!bind(listener,(struct sockaddr*)&a,sizeof a));assert(!listen(listener,4));
 int v[2];assert(!socketpair(AF_UNIX,SOCK_STREAM|SOCK_NONBLOCK,0,v));S.clients[0].fd=v[0];voice_peer=v[1];S.clients[0].mode=0;S.clients[0].hello=1;S.clients[0].deadline=UINT64_MAX;
}
static void append(unsigned event,const char *key,const char *value)
{
 unsigned char b[2048],kv[1600];struct ep_writer w={b,sizeof b,0,0},v={kv,sizeof kv,0,0};ep_uint(&w,1,event);
 if(key){ep_string(&v,1,key);ep_string(&v,2,value);ep_bytes(&w,2,kv,v.length);}assert(!w.error);
 struct client *c=&S.clients[0];size_t z=ef_plain_encode(c->rx+c->rx_n,sizeof c->rx-c->rx_n,92,b,w.length);assert(z);c->rx_n+=z;
}
static void server(int answer)
{
 if(peer<0)peer=accept(listener,NULL,NULL);
 if(peer<0){assert(errno==EAGAIN||errno==EWOULDBLOCK);return;}
 char b[4096];ssize_t n=recv(peer,b,sizeof b-1,MSG_DONTWAIT);
 if(n<0){assert(errno==EAGAIN||errno==EWOULDBLOCK);return;}
 if(!n){close(peer);peer=-1;return;}
 if(n>0){b[n]=0;assert(strstr(b,"\"cmd\":\"dismiss_remote\""));assert(strstr(b,"\"args\":{}"));dismisses++;}
 if(answer){assert(send(peer,reply,strlen(reply),MSG_NOSIGNAL)==(ssize_t)strlen(reply));close(peer);peer=-1;}
}
static void ticks(unsigned n,int answer)
{for(unsigned i=0;i<n;i++){jobs_tick();server(answer);client_tick(0,0);S.now+=10;}}
static void assert_native_stop(void)
{
 unsigned char b[4096];ssize_t n=recv(voice_peer,b,sizeof b,MSG_DONTWAIT);assert(n>0);size_t offset=0;unsigned stops=0;
 while(offset<(size_t)n){size_t used,len;unsigned type;assert(ef_parse(b+offset,(size_t)n-offset,0,&used,&type,&len)==1);
  if(type==90){assert(ep_get_uint(b+offset+used-len,len,1,1)==0);stops++;}offset+=used;}
 assert(stops==1&&"HA must be told to stop its stale pipeline reply");
}
int main(int argc,char **argv)
{
 assert(argc==3);init(argv[2]);const char *which=argv[1],*text="stop the timer";
 if(!strcmp(which,"sensors"))S.speech_text=1;
 if(!strcmp(which,"unrelated"))text="stop the music";
 if(!strcmp(which,"negated"))text="don't stop the timer";
 if(!strcmp(which,"pending"))text="cancel the timer";
 if(!strcmp(which,"new-timer"))text="start a timer for five minutes";
 if(!strcmp(which,"bare"))text="Stop!";
 if(!strcmp(which,"polite"))text="Please stop the timer.";
 if(!strcmp(which,"zero"))reply="{\"v\":1,\"id\":1,\"ok\":true,\"data\":{\"dismissed\":0}}\n";
 if(!strcmp(which,"rejected"))reply="{\"v\":1,\"id\":1,\"ok\":false,\"error\":{\"code\":\"io\"}}\n";
 if(!strcmp(which,"malformed"))reply="{\"v\":1,\"id\":1,\"ok\":true,\"data\":{\"dismissed\":\"1\"}}\n";
 if(!strcmp(which,"missing")){close(listener);listener=-1;unlink(timer_path);}
 if(!strcmp(which,"pool-full"))for(unsigned i=0;i<JOBS;i++)S.jobs[i].stage=3;
 /* Same received burst as HA STT_END followed immediately by INTENT_END.
  * Failure/zero must replay the conversation ID, not discard HA's reply. */
 append(4,"text",text);append(6,"conversation_id","ha-reply");append(7,"text","Timer not found");assert(!process_rx(0));
 int passthrough=!strcmp(which,"unrelated")||!strcmp(which,"negated")||!strcmp(which,"pending")||!strcmp(which,"new-timer")||!strcmp(which,"pool-full")||!strcmp(which,"missing");
 if(passthrough){assert(!strcmp(S.conversation,"ha-reply"));assert(!dismisses);}
 else {
  assert(S.clients[0].rx_n>0&&"HA reply must wait for timer dismissal ACK");assert(!S.conversation[0]);
  if(!strcmp(which,"cancelled")){ticks(2,0);assert(dismisses==1);user_cancel("fixture");client_tick(0,0);S.now+=2000;S.turn=2;S.pipeline=1;snprintf(S.conversation,sizeof S.conversation,"new-turn");ticks(5,1);assert(S.turn==2&&!strcmp(S.conversation,"new-turn")&&"old ACK must not cancel a replacement turn");}
  else if(!strcmp(which,"timeout")){ticks(60,0);assert(S.turn==2&&!strcmp(S.conversation,"ha-reply"));}
  else {ticks(8,1);assert(dismisses==1);if(!strcmp(which,"zero")||!strcmp(which,"rejected")||!strcmp(which,"malformed")){assert(S.turn==2&&!strcmp(S.conversation,"ha-reply"));}
   else {assert(!S.turn&&!S.playing&&"ring stop must end the HA reply");assert(!strcmp(S.result,"success"));assert(S.cancel_guard>S.now);assert(!S.clients[0].rx_n);assert(!S.last_reply[0]);assert_native_stop();}}
 }
 for(unsigned i=0;i<JOBS;i++)io_close(&S.jobs[i]);if(peer>=0)close(peer);if(listener>=0)close(listener);close(S.clients[0].fd);close(voice_peer);unlink(timer_path);unlink(status_path);esp_playback_close(&S.playback);
 printf("timer-stop %s: PASS\n",which);return 0;
}
