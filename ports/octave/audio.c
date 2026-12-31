/* OCTAVE diagnostic control adapter. No PCM or amplifier control. */
#include <sys/ioctl.h>
#include <sound/asound.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <signal.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <poll.h>
#include "adapter.h"
#include "json.h"
static int ctl;
static int volume(int requested){
 struct snd_ctl_elem_value v={0};
 v.id.iface=SNDRV_CTL_ELEM_IFACE_MIXER;
 strcpy((char*)v.id.name,"OCTAVE Muted DAC Volume");
 if(requested>=0){v.value.integer.value[0]=requested;if(ioctl(ctl,SNDRV_CTL_IOCTL_ELEM_WRITE,&v)<0)return -1;}
 v.value.integer.value[0]=-1;
 if(ioctl(ctl,SNDRV_CTL_IOCTL_ELEM_READ,&v)<0)return -1;
 long n=v.value.integer.value[0];return n>=0&&n<=100&&(requested<0||n==requested)?(int)n:-1;
}
static int handle(char *msg,char *reply,size_t cap){
 char cmd[64],*args,data[200];unsigned long id=0;int val=-1;
 if(le_adapter_parse_request(msg,cmd,sizeof cmd,&args,&id))return -1;
 if(!strcmp(cmd,"set_volume")){
  if(json_get_int(args,"volume",&val)!=1||val<0||val>100)return le_adapter_respond_err(reply,cap,id,"invalid volume");
 }else if(strcmp(cmd,"status"))return le_adapter_respond_err(reply,cap,id,"OCTAVE diagnostic: playback disabled");
 val=volume(val);if(val<0)return le_adapter_respond_err(reply,cap,id,"DAC readback failed");
 snprintf(data,sizeof data,"{\"volume\":%d,\"muted\":true,\"playback_available\":false,\"diagnostic\":true}",val);
 return le_adapter_respond_ok(reply,cap,id,data);
}
int main(void){
 struct snd_ctl_card_info card={0};signal(SIGPIPE,SIG_IGN);
 ctl=open("/dev/snd/controlC0",O_RDWR|O_CLOEXEC);
 if(ctl<0||ioctl(ctl,SNDRV_CTL_IOCTL_CARD_INFO,&card)<0||strcmp((char*)card.driver,"OctaveCS42526")||volume(-1)<0)return 2;
 int s=le_adapter_listen(LE_ADAPTER_AUDIO_SOCK);if(s<0||chmod(LE_ADAPTER_AUDIO_SOCK,0600))return 3;
 for(;;){struct pollfd p={s,POLLIN,0};if(poll(&p,1,-1)<1)break;int fd=le_adapter_accept(s);if(fd<0)continue;
 char msg[2048],reply[512];int pos=0;p.fd=fd;
 for(int tries=0;tries<8&&pos<2047&&poll(&p,1,300)>0;tries++){
 int n=read(fd,msg+pos,2047-pos);if(n<=0)break;pos+=n;msg[pos]=0;
 if(strchr(msg,'\n')){n=handle(msg,reply,sizeof reply);if(n>0&&n<(int)sizeof reply)(void)write(fd,reply,n);break;}}
 close(fd);}return 4;
}
