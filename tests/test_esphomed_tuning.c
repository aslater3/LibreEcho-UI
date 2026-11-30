/* Owner voice tuning in esphomed (#551): the STT pre-roll and the STT AGC
 * come from /data/libreecho/config and default to the long-standing
 * behaviour (200 ms pre-roll, no AGC).  Malformed or out-of-range values
 * keep the default; the AGC only touches audio when the owner sets it. */
#define _POSIX_C_SOURCE 200809L
#define main esphomed_main
static const char *tuning_dir_for_test;
#define LE_ESPHOME_TUNING_DIR tuning_dir_for_test
#ifndef ESPHOMED_SOURCE
#define ESPHOMED_SOURCE "../src/adapter/esphomed.c"
#endif
#include ESPHOMED_SOURCE
#undef main
#include <assert.h>

static void put(const char *name,const char *text){char p[512];snprintf(p,sizeof p,"%s/%s",tuning_dir_for_test,name);if(!text){(void)unlink(p);return;}FILE *f=fopen(p,"w");assert(f);fputs(text,f);fclose(f);}
static double rms(const int16_t *f,unsigned n){double s=0;for(unsigned i=0;i<n;i++)s+=(double)f[i]*f[i];return sqrt(s/n);}
static void tone(int16_t *f,unsigned n,double amplitude){for(unsigned i=0;i<n;i++)f[i]=(int16_t)lrint(amplitude*sin(2*3.14159265358979*440.0*i/16000.0));}
int main(int argc,char **argv){assert(argc==3);setbuf(stdout,NULL);tuning_dir_for_test=argv[2];memset(&S,0,sizeof S);
 if(!strcmp(argv[1],"defaults")){
  tuning_load();assert(S.tuning_loaded&&S.preroll_samples==3200&&"default pre-roll is 200 ms");assert(S.stt_agc_target==0.0f&&"STT AGC is off by default");
  int16_t f[320],g[320];tone(f,320,300.0);memcpy(g,f,sizeof f);for(int i=0;i<20;i++)capture_agc(f,320);assert(!memcmp(f,g,sizeof f)&&"AGC off must not touch audio");
 }else if(!strcmp(argv[1],"owner-values")){
  put("esphome-preroll-ms","80\n");put("esphome-stt-agc","3000\n");tuning_load();
  assert(S.preroll_samples==1280&&S.stt_agc_target==3000.0f);
  int16_t f[320];double before=0,after=0;for(int i=0;i<30;i++){tone(f,320,300.0);before=rms(f,320);capture_agc(f,320);after=rms(f,320);}
  assert(after>before*4.0&&"AGC on must lift quiet speech towards the target");
  put("esphome-preroll-ms","0");tuning_load();assert(S.preroll_samples==0&&"0 ms is a valid pre-roll");
 }else if(!strcmp(argv[1],"malformed-keeps-defaults")){
  static const char *const bad[]={"abc\n","-5\n","99999999999999999999\n"," 80\n","80ms\n","\n",""};
  for(size_t i=0;i<sizeof bad/sizeof bad[0];i++){put("esphome-preroll-ms",bad[i]);put("esphome-stt-agc",bad[i]);tuning_load();
   assert(S.preroll_samples==3200&&S.stt_agc_target==0.0f&&"malformed tuning must keep the defaults");}
  put("esphome-stt-agc","20001\n");put("esphome-preroll-ms","1001\n");tuning_load();assert(S.stt_agc_target==0.0f&&S.preroll_samples==3200&&"out of range keeps the defaults");
 }else assert(!"unknown test");
 put("esphome-preroll-ms",NULL);put("esphome-stt-agc",NULL);
 printf("%s: PASS\n",argv[1]);return 0;}
