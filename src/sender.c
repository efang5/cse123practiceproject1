#include "host.h"
#include <assert.h>
#include "switch.h"

struct timeval* host_get_next_expiring_timeval(Host* host) {
    // TODO: You should fill in this function so that it returns the 
    // timeval when next timeout should occur
    // 
    // 1) Check your send_window for the timeouts of the frames. 
    // 2) Return the timeout of a single frame. 
    struct timeval* earliest = NULL;

    for(int i = 0; i < glb_sysconfig.window_size; i++){
        struct send_window_slot* slot = &host->send_window[i];
        if(slot->frame == NULL || slot->timeout==NULL){
            continue;
        }
        if (earliest == NULL || timeval_usecdiff(slot->timeout, earliest) > 0){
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

    // TODO: Suggested steps for handling incoming ACKs
    //    1) Dequeue the ACK frame from host->incoming_frames_head
    //    2) Compute CRC of the ack frame to know whether it is corrupted
    //    3) Check if the ack is valid i.e. within the window slot 
    //    4) Implement logic as per sliding window protocol to track ACK for what frame is expected,
    //       and what to do when ACK for expected frame is received

    // Avoid compiler warning before parameter is used; remove when implemented
    (void)curr_timeval;
    LLnode* data_frames = NULL;

    while (ll_get_length(host->incoming_frames_head) > 0) {
        LLnode* node = ll_pop_node(&host->incoming_frames_head);
        Frame* frame = node->value;
        free(node);

        // remove if corrupted
        if (compute_crc8(convert_frame_to_char(frame)) != 0) {
            free(frame);
            continue;
        }

        // store datas to append
        if (frame->frm_typ == FRAME_TYPE_DATA) {
            ll_append_node(&data_frames, frame);
            continue;
        }

        uint8_t from = frame->src_id;
        uint8_t ack_num = frame->seq_num;
        free(frame);

        // We only continue if this a valid new ACK
        uint8_t lar = host->last_ack_rev[from];
        int increase = seq_num_diff(lar, ack_num);
        CongestionControl cc = host->cc[from];
        num_acks_received[from]++;

        if (increase == 0){
            num_dup_acks_for_this_rtt[from]++;
            cc.dup_acks++;
            if(cc.dup_acks == 3 && cc.state != cc_FRFT){
                cc.state = cc_FRFT;
                if(cc.cwnd/2 >= 2){
                    cc.ssthresh = cc.cwnd/2.0;
                }
                else{
                    cc.ssthresh = 2.0;
                }
                cc.cwnd = cc.ssthresh + 3.0;

                for(int i = 0; i < glb_sysconfig.window_size; i++){
                    struct send_window_slot* slot = &host->send_window[i];
                    if(slot->frame != NULL && slot->frame->dst_id != from && slot->frame->src_id == (lar + 1)){
                        if(slot->timeout != NULL){
                            free(slot->timeout);
                            slot->timeout = NULL;
                        }
                    }
                }
            }
            if(cc.dup_acks > 3 && cc.state == cc_FRFT){
                cc.cwnd += 1.0;
            }
            continue;
        }

        // continue used to skip to next if ack num is not valid
        if(increase < 1 || increase > glb_sysconfig.window_size){
            continue;
        }

        // free every frame from LAR + 1 to ack_num
        for(int i = 0; i < glb_sysconfig.window_size; i++){
            struct send_window_slot* slot = &host->send_window[i];
            if(slot->frame == NULL || slot->frame->dst_id != from){
                continue;
            }
            int d = seq_num_diff(lar, slot->frame->seq_num);
            if(d >= 1 && d <= increase) {
                free(slot->frame);
                free(slot->timeout);
                slot->frame = NULL;
                slot->timeout = NULL;
            }
        }
        host->last_ack_rev[from] = ack_num;
        if(cc.state == cc_FRFT){
            cc.cwnd = cc.ssthresh;
            cc.state = cc_AIMD;
        }
        else if(cc.state == cc_SS && cc.cwnd <= cc.ssthresh){
            cc.cwnd++;
        }
        else{
            cc.state = cc_AIMD;
            cc.cwnd += 1.0/cc.cwnd;
        }
    }

    // Put the data back for handle_incoming_data() to process
    while (ll_get_length(data_frames) > 0) {
        LLnode* node = ll_pop_node(&data_frames);
        ll_append_node(&host->incoming_frames_head, node->value);
        free(node);
    }

    if (host->id == glb_sysconfig.host_send_cc_id) {
        fprintf(cc_diagnostics,"%d,%d,%d,",host->round_trip_num, num_acks_received[glb_sysconfig.host_recv_cc_id], num_dup_acks_for_this_rtt[glb_sysconfig.host_recv_cc_id]); 
    }
}

void handle_input_cmds(Host* host, struct timeval curr_timeval) {
    // TODO: Suggested steps for handling input cmd
    //    1) Dequeue the Cmd from host->input_cmdlist_head
    //    2) Implement fragmentation if the message length is larger than FRAME_PAYLOAD_SIZE
    //    3) Set up the frame according to the protocol
    //    4) Append each frame to host->buffered_outframes_head

    int input_cmd_length = ll_get_length(host->input_cmdlist_head);

    while (input_cmd_length > 0) {
        // Pop a node off and update the input_cmd_length
        LLnode* ll_input_cmd_node = ll_pop_node(&host->input_cmdlist_head);
        input_cmd_length = ll_get_length(host->input_cmdlist_head);

        // Cast to Cmd type and free up the memory for the node
        Cmd* outgoing_cmd = (Cmd*) ll_input_cmd_node->value;
        free(ll_input_cmd_node);
 
        int msg_length = strlen(outgoing_cmd->message);

        int framed = 0;

        while (framed < msg_length) {
            // This frame carries up to FRAME_PAYLOAD_SIZE bytes
            int chunk = msg_length - framed;
            if (chunk > FRAME_PAYLOAD_SIZE) {
                chunk = FRAME_PAYLOAD_SIZE;
            }

            // calloc zeroes every byte, so unused data bytes are 0
            Frame* frame = calloc(1, sizeof(Frame));
            frame->remaining_msg_bytes = msg_length - framed - chunk;
            frame->dst_id = outgoing_cmd->dst_id;
            frame->src_id = outgoing_cmd->src_id;
            frame->seq_num = host->next_seq_num[outgoing_cmd->dst_id];
            host->next_seq_num[outgoing_cmd->dst_id]++;   // wraps 255 -> 0
            frame->frm_typ = FRAME_TYPE_DATA;
            frame->data_len = chunk;
            memcpy(frame->data, outgoing_cmd->message + framed, chunk);

            // CRC goes in last, after every other field is set
            frame->crc = 0;
            frame->crc = compute_crc8(convert_frame_to_char(frame));
            
            ll_append_node(&host->buffered_outframes_head, frame);
            framed += chunk;
        }
    }

    // Avoid compiler warning before parameter is used; remove when implemented
    (void)curr_timeval;
}

void handle_timedout_frames(Host* host, struct timeval curr_timeval) {

    // TODO: Detect frames that have timed out
    // Check your send_window for the frames that have timed out and set send_window[i]->timeout = NULL
    // You will re-send the actual frames and set the timeout in handle_outgoing_frames()

    // checks if any timeout occurs
    int timedout = 0;
    struct send_window_slot* save;
    for (int i = 0; i < glb_sysconfig.window_size; i++) {
        struct send_window_slot* slot = &host->send_window[i];
        if (slot->frame != NULL && slot->timeout != NULL && timeval_usecdiff(&curr_timeval, slot->timeout) <= 0) {
            save = slot;
            timedout = 1;
        }
    }

    if(!timedout){
        return;
    }

    // since there was a timeout all of them need to be resent
    for (int i = 0; i < glb_sysconfig.window_size; i++) {
        struct send_window_slot* slot = &host->send_window[i];
        if (slot->frame != NULL && slot->timeout != NULL) {
            free(slot->timeout);
            slot->timeout = NULL;
        }
    }
    CongestionControl cc = host->cc[save->frame->dst_id];
    cc.ssthresh = cc.cwnd/2.0;
    cc.cwnd = 1.0;
    cc.state = cc_SS;
    cc.dup_acks = 0;
}

void handle_outgoing_frames(Host* host, struct timeval curr_timeval) {

    long additional_ts = 0; 

    if (timeval_usecdiff(&curr_timeval, host->latest_timeout) > 0) {
        memcpy(&curr_timeval, host->latest_timeout, sizeof(struct timeval)); 
    }

    int dst;
    for(int i = 0; i < glb_sysconfig.window_size; i++){
        struct send_window_slot* slot = &host->send_window[i];
        if(slot->frame != NULL){
            dst = slot->frame->dst_id;
            break;
        }
    }
    int max_window = glb_sysconfig.window_size;
    max_window = min(max_window, host->cc[dst].cwnd);
    if(max_window < 1){
        max_window = 1;
    }

    int sent = 0;
    // Resend every frame whose timer expired(timeout = NULL) as long as less than max_window have been resent
    for (int i = 0; i < glb_sysconfig.window_size && sent < max_window; i++) {
        struct send_window_slot* slot = &host->send_window[i];
        if (slot->frame != NULL && slot->timeout == NULL) {
            Frame* copy = malloc(sizeof(Frame));
            memcpy(copy, slot->frame, sizeof(Frame));
            ll_append_node(&host->outgoing_frames_head, copy);
            slot->timeout = malloc(sizeof(struct timeval));
            memcpy(slot->timeout, &curr_timeval, sizeof(struct timeval));
            timeval_usecplus(slot->timeout, TIMEOUT_INTERVAL_USEC + additional_ts);

            // keep 10 ms between calls to prevent them from colliding
            additional_ts += 10000;
            sent++;
        }
    }

    //TODO: The code is incomplete and needs to be changed to have a correct behavior
    //Suggested steps: 
    //1) Within the for loop, check if the window is not full and there's space to send more frames 
    //2) If there is, pop from the buffered_outframes_head queue and fill your send_window_slot data structure with appropriate fields. 
    //3) Append the popped frame to the host->outgoing_frames_head
    for (int i = 0; i < glb_sysconfig.window_size && ll_get_length(host->buffered_outframes_head) > 0 && sent < max_window; i++) {
        if (host->send_window[i].frame == NULL) {
            LLnode* ll_outframe_node = ll_pop_node(&host->buffered_outframes_head);
            Frame* outgoing_frame = ll_outframe_node->value; 

            ll_append_node(&host->outgoing_frames_head, outgoing_frame); 
            
            //Set a timeout for this frame
            //NOTE: Each dataframe(not ack frame) that is appended to the 
            //host->outgoing_frames_head has to have a 10ms offset from 
            //the previous frame to enable selective retransmission mechanism. 
            //Already implemented below
            struct timeval* next_timeout = malloc(sizeof(struct timeval));
            memcpy(next_timeout, &curr_timeval, sizeof(struct timeval)); 
            timeval_usecplus(next_timeout, TIMEOUT_INTERVAL_USEC + additional_ts);
            additional_ts += 10000; //ADD ADDITIONAL 10ms

            Frame* copy = malloc(sizeof(Frame));
            memcpy(copy, outgoing_frame, sizeof(Frame));
            host->send_window[i].frame = copy;
            host->send_window[i].timeout = next_timeout;

            free(ll_outframe_node);
            sent++;
        }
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
