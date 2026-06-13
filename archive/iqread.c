// iqread.c  --  data-path-only test: read 0x84 with NO 0x01 writes.
//
// Hypothesis: the 0x84 bulk IN is an ordinary blocking read that fills once the
// rig produces I/Q. Activation is done OUT OF BAND (via the normal CI-V control
// port, or the rig menu) -- this tool does not touch CI-V or the 0x01 request
// channel at all. It does the EP0 preamble (vendor 0x03 reads/write, known to
// work) then just blocking-reads 0x84 with a long timeout.
//
// Usage: activate I/Q output first (rigctl '1A 0B 01' on the control port, or
// the front-panel/menu), then run this.
//
// Build:  cc -O2 -Wall -o iqread iqread.c -lusb-1.0

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <libusb-1.0/libusb.h>

#define VID 0x0c26
#define PID 0x004b
#define EP_IQ_IN 0x84
#define READ_LEN 0x10000
#define READ_TIMEOUT_MS 5000

static volatile sig_atomic_t stop = 0;
static void on_sig(int s){ (void)s; stop = 1; }

static double now_s(void){
	struct timespec ts; clock_gettime(CLOCK_MONOTONIC,&ts);
	return ts.tv_sec + ts.tv_nsec*1e-9;
}

static void vctl_in(libusb_device_handle *h, uint16_t widx){
	uint8_t b[8]={0};
	int rc=libusb_control_transfer(h,
		LIBUSB_ENDPOINT_IN|LIBUSB_REQUEST_TYPE_VENDOR|LIBUSB_RECIPIENT_DEVICE,
		0x03,0x0001,widx,b,4,1000);
	printf("vIN 0x03 wIndex=%04x rc=%d", widx, rc);
	if(rc>0){printf(" data=");for(int i=0;i<rc;i++)printf("%02x",b[i]);}
	printf("\n");
}

int main(int argc, char **argv){
	const char *dump = (argc>1)? argv[1] : NULL;
	FILE *df = NULL;
	if(dump){ df = strcmp(dump,"-")?fopen(dump,"wb"):stdout; if(!df){perror("fopen");return 1;} }

	signal(SIGINT,on_sig);
	libusb_context *ctx=NULL; libusb_device_handle *h=NULL;
	libusb_init(&ctx);
	h=libusb_open_device_with_vid_pid(ctx,VID,PID);
	if(!h){fprintf(stderr,"not found\n");return 1;}
	libusb_set_auto_detach_kernel_driver(h,1);
	if(libusb_claim_interface(h,1)){fprintf(stderr,"claim iface1 failed\n");return 1;}

	// EP0 preamble (known-good vendor reads + the 00142301 write).
	uint8_t cfg[4]={0x00,0x14,0x23,0x01};
	vctl_in(h,0x8000);
	libusb_control_transfer(h,
		LIBUSB_ENDPOINT_OUT|LIBUSB_REQUEST_TYPE_VENDOR|LIBUSB_RECIPIENT_DEVICE,
		0x03,0x0001,0x8000,cfg,4,1000);
	vctl_in(h,0x8400);

	fprintf(stderr,"reading 0x84 (no 0x01 writes). activate I/Q out-of-band now.\n");
	fprintf(stderr,"Ctrl-C to stop.\n");

	uint8_t *buf=malloc(READ_LEN);
	uint64_t total=0; double t0=now_s(), tmark=t0; uint64_t bmark=0; uint64_t reads=0, tos=0;

	while(!stop){
		int got=0;
		int rc=libusb_bulk_transfer(h,EP_IQ_IN,buf,READ_LEN,&got,READ_TIMEOUT_MS);
		if(rc==0 && got>0){
			total+=got; reads++;
			if(df) fwrite(buf,1,got,df);
		} else if(rc==LIBUSB_ERROR_TIMEOUT){
			tos++;
			fprintf(stderr,"  read timeout (%llu) got=%d -- is I/Q activated?\n",
				(unsigned long long)tos,got);
			if(tos>=3 && total==0){
				fprintf(stderr,"no data after 3 timeouts; pipe status:\n");
				vctl_in(h,0x8400);
			}
		} else {
			fprintf(stderr,"  read rc=%d (%s) got=%d\n",rc,libusb_error_name(rc),got);
			break;
		}
		double t=now_s();
		if(!df && t-tmark>=1.0){
			double mbps=(double)(total-bmark)/(t-tmark)/1e6;
			fprintf(stderr,"\r%.1fs %.2f MB/s %.3f MS/s total %.1f MB reads %llu   ",
				t-t0,mbps,mbps/4,(double)total/1e6,(unsigned long long)reads);
			fflush(stderr); tmark=t; bmark=total;
		}
	}
	fprintf(stderr,"\nstopped. total %.1f MB in %llu reads, %llu timeouts\n",
		(double)total/1e6,(unsigned long long)reads,(unsigned long long)tos);

	free(buf);
	libusb_release_interface(h,1);
	libusb_close(h);
	libusb_exit(ctx);
	if(df && df!=stdout) fclose(df);
	return 0;
}
