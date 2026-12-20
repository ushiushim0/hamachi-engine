/* Android's performance hints for the guest's CPU and GPU threads (adpf.c). */
#ifndef HENGE_ANDROID_ADPF_H
#define HENGE_ANDROID_ADPF_H

void hv_adpf_start(void);    /* once: the hint thread (HV_ADPF=0: starts off) */
void hv_adpf_add_self(void); /* the calling thread is a guest CPU's */
void hv_adpf_set(int on);    /* off closes the session; on opens one again */
void hv_affinity_set(int mode); /* which cores run the guest's CPUs (HV_AFFINITY, adpf.c) */

#endif
