#include "host.h"
#include <assert.h>
#include "switch.h"

// Append a frame's payload to the message being rebuilt.
// If this was the last frame of the message, print it and reset.
static void deliver_frame(Host* host, RecvState* rs, Frame* frame) {
    // Make sure msg has room for the new bytes plus a '\0'
    int needed = rs->msg_len + frame->data_len + 1;
    if (needed > rs->msg_cap) {
        int new_cap = (rs->msg_cap == 0) ? 64 : rs->msg_cap;
        while (new_cap < needed) {
            new_cap *= 2;
        }
        rs->msg = realloc(rs->msg, new_cap);
        assert(rs->msg);
        rs->msg_cap = new_cap;
    }

    // Copy exactly data_len bytes onto the end, then terminate the string
    memcpy(rs->msg + rs->msg_len, frame->data, frame->data_len);
    rs->msg_len += frame->data_len;
    rs->msg[rs->msg_len] = '\0';

    // remaining_msg_bytes == 0 means nothing comes after this frame
    if (frame->remaining_msg_bytes == 0) {
        printf("<RECV_%d>:[%s]\n", host->id, rs->msg);
        rs->msg_len = 0;
    }
}

// Return the buffer slot holding the frame with this seq_num, or -1 if none.
static int find_buffered(RecvState* rs, uint8_t seq) {
    for (int i = 0; i < glb_sysconfig.window_size; i++) {
        if (rs->buffer[i] != NULL && rs->buffer[i]->seq_num == seq) {
            return i;
        }
    }
    return -1;
}

// Queue a cumulative ACK for `dst` saying "I have everything through ack_num".
static void send_ack(Host* host, uint8_t dst, uint8_t ack_num) {
    Frame* ack = calloc(1, sizeof(Frame));
    assert(ack);
    ack->remaining_msg_bytes = 0;
    ack->dst_id = dst;
    ack->src_id = host->id;
    ack->seq_num = ack_num;
    ack->frm_typ = FRAME_TYPE_ACK;
    ack->data_len = 0;
    set_frame_crc(ack);
    ll_append_node(&host->outgoing_frames_head, ack);
}

// Handle one good data frame: buffer it if it's in the window,
// deliver everything now in order, then send a cumulative ACK.
static void handle_data_frame(Host* host, Frame* frame) {
    uint8_t src = frame->src_id;
    RecvState* rs = &host->recv_states[src];
    int offset = seq_num_diff(rs->lfr, frame->seq_num);

    // Inside the window (lfr+1 .. lfr+RWS) and not already buffered?
    if (offset >= 1 && offset <= glb_sysconfig.window_size &&
        find_buffered(rs, frame->seq_num) == -1) {

        // Store it in an empty slot
        for (int i = 0; i < glb_sysconfig.window_size; i++) {
            if (rs->buffer[i] == NULL) {
                rs->buffer[i] = frame;
                frame = NULL;
                break;
            }
        }

        // Slide the window: deliver lfr+1, lfr+2, ... while we have them
        int idx;
        while ((idx = find_buffered(rs, (uint8_t)(rs->lfr + 1))) != -1) {
            Frame* next = rs->buffer[idx];
            rs->buffer[idx] = NULL;
            deliver_frame(host, rs, next);
            rs->lfr = next->seq_num;
            free(next);
        }
    }

    // Always ACK, even duplicates: maybe the sender lost our last ACK
    send_ack(host, src, rs->lfr);

    // If we didn't keep the frame (duplicate / out of window), free it
    free(frame);
}

void handle_incoming_frames(Host* host) {
    // ACKs found here belong to the sender side; set them aside
    LLnode* ack_frames = NULL;

    while (ll_get_length(host->incoming_frames_head) > 0) {
        LLnode* node = ll_pop_node(&host->incoming_frames_head);
        Frame* inframe = node->value;
        free(node);

        // 1) Corrupted? Drop it silently. The sender will time out and resend.
        if (is_frame_corrupted(inframe)) {
            free(inframe);
            continue;
        }

        // 2) An ACK? Not ours to handle here.
        if (inframe->frm_typ == FRAME_TYPE_ACK) {
            ll_append_node(&ack_frames, inframe);
            continue;
        }

        // 3) A data frame: run the sliding window logic
        handle_data_frame(host, inframe);
    }

    // Put the ACKs back for handle_incoming_acks() to process
    while (ll_get_length(ack_frames) > 0) {
        LLnode* node = ll_pop_node(&ack_frames);
        ll_append_node(&host->incoming_frames_head, node->value);
        free(node);
    }
}

void run_receivers() {
    int recv_order[glb_num_hosts]; 
    get_rand_seq(glb_num_hosts, recv_order); 

    for (int i = 0; i < glb_num_hosts; i++) {
        int recv_id = recv_order[i]; 
        handle_incoming_frames(&glb_hosts_array[recv_id]); 
    }
}