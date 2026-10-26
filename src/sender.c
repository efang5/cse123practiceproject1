#include "host.h"
#include <assert.h>
#include "switch.h"

// Destination of the frames currently in the window, or -1 if it's empty.
static int window_dst(Host* host) {
    for (int i = 0; i < glb_sysconfig.window_size; i++) {
        if (host->send_window[i].frame != NULL) {
            return host->send_window[i].frame->dst_id;
        }
    }
    return -1;
}

// Index of an empty window slot, or -1 if the window is full.
static int free_window_slot(Host* host) {
    for (int i = 0; i < glb_sysconfig.window_size; i++) {
        if (host->send_window[i].frame == NULL) {
            return i;
        }
    }
    return -1;
}

// Free a slot's frame and timer and mark the slot empty.
static void clear_window_slot(struct send_window_slot* slot) {
    free(slot->frame);
    free(slot->timeout);
    slot->frame = NULL;
    slot->timeout = NULL;
}

// Heap copy of a frame (the switch frees whatever we hand it).
static Frame* copy_frame(Frame* frame) {
    Frame* copy = malloc(sizeof(Frame));
    assert(copy);
    memcpy(copy, frame, sizeof(Frame));
    return copy;
}

// Number of frames to `dst` currently in the send window.
static int frames_outstanding_to(Host* host, int dst) {
    int count = 0;
    for (int i = 0; i < glb_sysconfig.window_size; i++) {
        if (host->send_window[i].frame != NULL &&
            host->send_window[i].frame->dst_id == dst) {
            count++;
        }
    }
    return count;
}

// Window slot holding the frame to `dst` with sequence number `seq`, or NULL.
static struct send_window_slot* find_slot(Host* host, int dst, uint8_t seq) {
    for (int i = 0; i < glb_sysconfig.window_size; i++) {
        struct send_window_slot* slot = &host->send_window[i];
        if (slot->frame != NULL && slot->frame->dst_id == dst &&
            slot->frame->seq_num == seq) {
            return slot;
        }
    }
    return NULL;
}

// New timer = base + 100ms + offset.
static struct timeval* make_timeout(struct timeval* base, long offset_usec) {
    struct timeval* t = malloc(sizeof(struct timeval));
    assert(t);
    memcpy(t, base, sizeof(struct timeval));
    timeval_usecplus(t, TIMEOUT_INTERVAL_USEC + offset_usec);
    return t;
}

struct timeval* host_get_next_expiring_timeval(Host* host) {
    // Earliest pending timer in the window, or NULL if none
    struct timeval* earliest = NULL;
    for (int i = 0; i < glb_sysconfig.window_size; i++) {
        struct send_window_slot* slot = &host->send_window[i];
        if (slot->frame == NULL || slot->timeout == NULL) {
            continue;
        }
        if (earliest == NULL || timeval_usecdiff(slot->timeout, earliest) > 0) {
            earliest = slot->timeout;
        }
    }
    return earliest;
}

void handle_incoming_acks(Host* host, struct timeval curr_timeval) {

    // Num of acks received from each receiver
    uint8_t num_acks_received[glb_num_hosts]; 
    memset(num_acks_received, 0, glb_num_hosts); 

    // Num of duplicate acks received from each receiver this rtt
    uint8_t num_dup_acks_for_this_rtt[glb_num_hosts];     //PA1b
    memset(num_dup_acks_for_this_rtt, 0, glb_num_hosts); 

    // Data frames that land here belong to the receiver; set them aside
    LLnode* data_frames = NULL;

    while (ll_get_length(host->incoming_frames_head) > 0) {
        LLnode* node = ll_pop_node(&host->incoming_frames_head);
        Frame* frame = node->value;
        free(node);

        // Drop corrupted frames
        if (is_frame_corrupted(frame)) {
            free(frame);
            continue;
        }

        // Not an ACK? Leave it for the receiver
        if (frame->frm_typ != FRAME_TYPE_ACK) {
            ll_append_node(&data_frames, frame);
            continue;
        }

        uint8_t from = frame->src_id;
        uint8_t ack_num = frame->seq_num;
        free(frame);

        CongestionControl* cc = &host->cc[from];
        num_acks_received[from]++;            // every valid ACK, dup or not

        uint8_t lar = host->last_ack_recv[from];
        int advance = seq_num_diff(lar, ack_num);

        // Duplicate ACK: acks nothing new while frames are still in flight
        if (advance == 0 && frames_outstanding_to(host, from) > 0) {
            num_dup_acks_for_this_rtt[from]++;
            cc->dup_acks++;

            if (cc->dup_acks == 3 && cc->state != cc_FRFT) {
                // Fast retransmit + enter fast recovery
                double half = cc->cwnd / 2.0;
                cc->ssthresh = (half < 2.0) ? 2.0 : half;
                cc->cwnd = cc->ssthresh + 3.0;
                cc->state = cc_FRFT;

                // Clearing the timer makes handle_outgoing_frames resend
                // LAR+1 later in this same round (and give it a new timer)
                struct send_window_slot* lost = find_slot(host, from, (uint8_t)(lar + 1));
                if (lost != NULL && lost->timeout != NULL) {
                    free(lost->timeout);
                    lost->timeout = NULL;
                }
            } else if (cc->dup_acks > 3 && cc->state == cc_FRFT) {
                cc->cwnd += 1.0;              // inflate for each extra dup ACK
            }
            continue;
        }

        // Stale or out-of-range ACK: ignore
        if (advance < 1 || advance > glb_sysconfig.window_size) {
            continue;
        }

        // Cumulative: free every frame to `from` with seq in LAR+1 .. ack_num
        for (int i = 0; i < glb_sysconfig.window_size; i++) {
            struct send_window_slot* slot = &host->send_window[i];
            if (slot->frame == NULL || slot->frame->dst_id != from) {
                continue;
            }
            int d = seq_num_diff(lar, slot->frame->seq_num);
            if (d >= 1 && d <= advance) {
                clear_window_slot(slot);
            }
        }
        host->last_ack_recv[from] = ack_num;

        // New data acked: update the congestion window
        cc->dup_acks = 0;
        if (cc->state == cc_FRFT) {
            cc->cwnd = cc->ssthresh;          // deflate, leave fast recovery
            cc->state = cc_AIMD;
        } else if (cc->state == cc_SS && cc->cwnd <= cc->ssthresh) {
            cc->cwnd += 1.0;                  // slow start
            cc->state = (cc->cwnd > cc->ssthresh) ? cc_AIMD : cc_SS;
        } else {
            cc->cwnd += 1.0 / cc->cwnd;       // additive increase
            cc->state = cc_AIMD;
        }
    }

    // Put data frames back for the receiver
    while (ll_get_length(data_frames) > 0) {
        LLnode* node = ll_pop_node(&data_frames);
        ll_append_node(&host->incoming_frames_head, node->value);
        free(node);
    }

    (void)curr_timeval;

    if (host->id == glb_sysconfig.host_send_cc_id) {
        fprintf(cc_diagnostics,"%d,%d,%d,",host->round_trip_num, num_acks_received[glb_sysconfig.host_recv_cc_id], num_dup_acks_for_this_rtt[glb_sysconfig.host_recv_cc_id]); 
    }
}

void handle_input_cmds(Host* host, struct timeval curr_timeval) {
    // Turn every queued command into one or more frames
    while (ll_get_length(host->input_cmdlist_head) > 0) {
        // Take the next command off the queue
        LLnode* ll_input_cmd_node = ll_pop_node(&host->input_cmdlist_head);
        Cmd* outgoing_cmd = (Cmd*) ll_input_cmd_node->value;
        free(ll_input_cmd_node);

        int msg_length = strlen(outgoing_cmd->message);
        // how many bytes of the message have been framed so far
        int offset = 0;

        while (offset < msg_length) {
            // This frame carries up to FRAME_PAYLOAD_SIZE bytes
            int chunk = msg_length - offset;
            if (chunk > FRAME_PAYLOAD_SIZE) {
                chunk = FRAME_PAYLOAD_SIZE;
            }

            // calloc zeroes every byte, so unused data bytes are 0
            Frame* frame = calloc(1, sizeof(Frame));
            assert(frame);

            frame->remaining_msg_bytes = msg_length - offset - chunk;
            frame->dst_id = outgoing_cmd->dst_id;
            frame->src_id = outgoing_cmd->src_id;
            frame->seq_num = host->next_seq_num[outgoing_cmd->dst_id];
            host->next_seq_num[outgoing_cmd->dst_id]++;   // wraps 255 -> 0
            frame->frm_typ = FRAME_TYPE_DATA;
            frame->data_len = chunk;
            memcpy(frame->data, outgoing_cmd->message + offset, chunk);

            // CRC goes in last, after every other field is set
            set_frame_crc(frame);
            
            ll_append_node(&host->buffered_outframes_head, frame);
            offset += chunk;
        }

        free(outgoing_cmd->message);
        free(outgoing_cmd);
    }

    (void)curr_timeval;
}

void handle_timedout_frames(Host* host, struct timeval curr_timeval) {
    // Did any frame's timer expire?
    int timed_out = 0;
    for (int i = 0; i < glb_sysconfig.window_size; i++) {
        struct send_window_slot* slot = &host->send_window[i];
        if (slot->frame != NULL && slot->timeout != NULL &&
            timeval_usecdiff(&curr_timeval, slot->timeout) <= 0) {
            timed_out = 1;
            break;
        }
    }
    if (!timed_out) {
        return;
    }

    // Timeout: ssthresh = cwnd/2, cwnd = 1, back to slow start
    int dst = window_dst(host);
    CongestionControl* cc = &host->cc[dst];
    cc->ssthresh = cc->cwnd / 2.0;
    cc->cwnd = 1.0;
    cc->state = cc_SS;
    cc->dup_acks = 0;

    // Clear every timer in the window; handle_outgoing_frames resends
    // them (oldest first, limited by cwnd)
    for (int i = 0; i < glb_sysconfig.window_size; i++) {
        struct send_window_slot* slot = &host->send_window[i];
        if (slot->frame != NULL && slot->timeout != NULL) {
            free(slot->timeout);
            slot->timeout = NULL;
        }
    }
}

void handle_outgoing_frames(Host* host, struct timeval curr_timeval) {

    long additional_ts = 0; 

    if (timeval_usecdiff(&curr_timeval, host->latest_timeout) > 0) {
        memcpy(&curr_timeval, host->latest_timeout, sizeof(struct timeval)); 
    }

    // Who this window is talking to (one receiver at a time)
    int dst = window_dst(host);
    if (dst == -1 && ll_get_length(host->buffered_outframes_head) > 0) {
        dst = ((Frame*) ll_peek_node(host->buffered_outframes_head))->dst_id;
    }

    // Max_Window = min(cwnd, rwin)
    int max_window = glb_sysconfig.window_size;
    if (dst != -1 && (int) host->cc[dst].cwnd < max_window) {
        max_window = (int) host->cc[dst].cwnd;
    }
    if (max_window < 1) {
        max_window = 1;
    }

    // Resend frames whose timer was cleared, oldest first, at most max_window
    int resent = 0;
    if (dst != -1) {
        uint8_t lar = host->last_ack_recv[dst];
        for (int k = 1; k <= glb_sysconfig.window_size && resent < max_window; k++) {
            struct send_window_slot* slot = find_slot(host, dst, (uint8_t)(lar + k));
            if (slot != NULL && slot->timeout == NULL) {
                ll_append_node(&host->outgoing_frames_head, copy_frame(slot->frame));
                slot->timeout = make_timeout(&curr_timeval, additional_ts);
                additional_ts += 10000;   // 10ms gap between frames
                resent++;
            }
        }
    }

    // Move new frames into the window while there's room under max_window
    while (ll_get_length(host->buffered_outframes_head) > 0) {
        Frame* next = ll_peek_node(host->buffered_outframes_head);

        // Only one receiver at a time
        int cur_dst = window_dst(host);
        if (cur_dst != -1 && cur_dst != next->dst_id) {
            break;
        }

        // Congestion window full
        if (frames_outstanding_to(host, next->dst_id) >= max_window) {
            break;
        }

        // Its seq must be within LAR+1 .. LAR+SWS
        int ahead = seq_num_diff(host->last_ack_recv[next->dst_id], next->seq_num);
        if (ahead < 1 || ahead > glb_sysconfig.window_size) {
            break;
        }

        // Need an empty slot
        int idx = free_window_slot(host);
        if (idx == -1) {
            break;
        }

        // Take it off the queue; the window keeps the original
        LLnode* node = ll_pop_node(&host->buffered_outframes_head);
        Frame* frame = node->value;
        free(node);

        host->send_window[idx].frame = frame;
        host->send_window[idx].timeout = make_timeout(&curr_timeval, additional_ts);
        additional_ts += 10000;   // 10ms gap between frames

        // The network gets a copy
        ll_append_node(&host->outgoing_frames_head, copy_frame(frame));
    }

    memcpy(host->latest_timeout, &curr_timeval, sizeof(struct timeval)); 
    timeval_usecplus(host->latest_timeout, additional_ts);
    
    //NOTE:
    // Don't worry about latest_timeout field for PA1a, but you need to understand what it does.
    // You may or may not use it in PA1b when you implement fast recovery & fast retransmit in handle_incoming_acks(). 
    // If you choose to retransmit a frame in handle_incoming_acks() in PA1b, all you need to do is:

    // ****************************************
    // long additional_ts = 0; 
    // if (timeval_usecdiff(&curr_timeval, host->latest_timeout) > 0) {
    //     memcpy(&curr_timeval, host->latest_timeout, sizeof(struct timeval)); 
    // }

    //  YOUR FRFT CODE FOES HERE

    // memcpy(host->latest_timeout, &curr_timeval, sizeof(struct timeval)); 
    // timeval_usecplus(host->latest_timeout, additional_ts);
    // ****************************************


    // It essentially fixes the following problem:
    
    // 1) You send out 8 frames from sender0. 
    // Frame 1: curr_time + 0.1 + additional_ts(0.01) 
    // Frame 2: curr_time + 0.1 + additional_ts(0.02) 
    // …

    // 2) Next time you send frames from sender0
    // Curr_time could be less than previous_curr_time + 0.1 + additional_ts. 
    // which means for example frame 9 will potentially timeout faster than frame 6 which shouldn’t happen. 

    // Latest timeout fixes that. 

}

// WE HIGHLY RECOMMEND TO NOT MODIFY THIS FUNCTION
void run_senders() {
    int sender_order[glb_num_hosts]; 
    get_rand_seq(glb_num_hosts, sender_order); 

    for (int i = 0; i < glb_num_hosts; i++) {
        int sender_id = sender_order[i]; 
        struct timeval curr_timeval;

        gettimeofday(&curr_timeval, NULL);

        Host* host = &glb_hosts_array[sender_id]; 

        // Check whether anything has arrived
        int input_cmd_length = ll_get_length(host->input_cmdlist_head);
        int inframe_queue_length = ll_get_length(host->incoming_frames_head);
        struct timeval* next_timeout = host_get_next_expiring_timeval(host); 
        
        // Conditions to "wake up" the host:
        //    1) Acknowledgement or new command
        //    2) Timeout      
        int incoming_frames_cmds = (input_cmd_length != 0) | (inframe_queue_length != 0); 
        long reached_timeout = (next_timeout != NULL) && (timeval_usecdiff(&curr_timeval, next_timeout) <= 0);

        host->awaiting_ack = 0; 
        host->active = 0; 
        host->csv_out = 0; 

        if (incoming_frames_cmds || reached_timeout) {
            host->round_trip_num += 1; 
            host->csv_out = 1; 
            
            // Implement this
            handle_input_cmds(host, curr_timeval); 
            // Implement this
            handle_incoming_acks(host, curr_timeval);
            // Implement this
            handle_timedout_frames(host, curr_timeval);
            // Implement this
            handle_outgoing_frames(host, curr_timeval); 
        }

        //Check if we are waiting for acks
        for (int j = 0; j < glb_sysconfig.window_size; j++) {
            if (host->send_window[j].frame != NULL) {
                host->awaiting_ack = 1; 
                break; 
            }
        }

        //Condition to indicate that the host is active 
        if (host->awaiting_ack || ll_get_length(host->buffered_outframes_head) > 0) {
            host->active = 1; 
        }
    }
}
