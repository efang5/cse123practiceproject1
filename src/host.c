#include "host.h"
#include "sender.h"
#include "receiver.h"
#include "switch.h"
#include <assert.h>

void init_host(Host* host, int id) {
    host->id = id;
    host->active = 0; 
    host->awaiting_ack = 0; 
    host->round_trip_num = 0; 
    host->csv_out = 0; 
    
    host->input_cmdlist_head = NULL;
    host->incoming_frames_head = NULL; 
    host->buffered_outframes_head = NULL; 
    host->outgoing_frames_head = NULL; 
    host->send_window = calloc(glb_sysconfig.window_size, sizeof(struct send_window_slot)); 
    for (int i = 0; i < glb_sysconfig.window_size; i++) {
        host->send_window[i].frame = NULL;
        host->send_window[i].timeout = NULL;
    }
    host->latest_timeout = malloc(sizeof(struct timeval));
    gettimeofday(host->latest_timeout, NULL);

    // One sequence counter per destination, all starting at 0
    host->next_seq_num = calloc(glb_num_hosts, sizeof(uint8_t));

    // LAR starts at 255, so the first frame allowed out is seq 0
    host->last_ack_recv = calloc(glb_num_hosts, sizeof(uint8_t));
    for (int i = 0; i < glb_num_hosts; i++) {
        host->last_ack_recv[i] = MAX_SEQ_NUM;
    }

    // Receiver state for every possible sender
    host->recv_states = calloc(glb_num_hosts, sizeof(RecvState));
    for (int i = 0; i < glb_num_hosts; i++) {
        host->recv_states[i].lfr = MAX_SEQ_NUM;   // 255, so the first expected frame is 0
        host->recv_states[i].buffer = calloc(glb_sysconfig.window_size, sizeof(Frame*));
        host->recv_states[i].msg = NULL;
        host->recv_states[i].msg_len = 0;
        host->recv_states[i].msg_cap = 0;
    }

    // *********** PA1b ONLY ***********
    host->cc = calloc(glb_num_hosts, sizeof(CongestionControl));
    for (int i = 0; i < glb_num_hosts; i++) {
        host->cc[i].cwnd = 1.0; 
        host->cc[i].ssthresh = (double)glb_sysconfig.window_size; 
        host->cc[i].dup_acks = 0; 
        host->cc[i].state = cc_SS; 
    }
}

void run_hosts() {
    run_senders(); 
    send_data_frames(); 
    run_receivers(); 
    send_ack_frames(); 
}