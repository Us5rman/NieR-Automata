#include "gs_list_spv.h"

#define GSL_MAX 4096

typedef struct { uint32_t tris, first; int32_t base_vertex; uint32_t index16, count_word, list_word; } gsl_push;
typedef struct { VkDescriptorBufferInfo b[3]; gsl_push pc; uint64_t count_addr, list_addr, list_size; } gsl_job;

static struct { int state, n; VkPipeline pipe; VkPipelineLayout layout; gsl_job job[GSL_MAX]; } GSL;

static int gsl_init(void) {
    if (GSL.state) return GSL.state > 0;
    GSL.state = -1;
    VkDescriptorSetLayoutBinding b[3];
    for (uint32_t i = 0; i < 3; i++) b[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, .bindingCount = 3, .pBindings = b};
    VkDescriptorSetLayout sl;
    if (!V.push_desc || vk.vkCreateDescriptorSetLayout(V.dev, &li, NULL, &sl)) return 0;
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(gsl_push)};
    VkPipelineLayoutCreateInfo pi = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &sl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if (vk.vkCreatePipelineLayout(V.dev, &pi, NULL, &GSL.layout)) return 0;
    VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof vka_gs_list_spv, .pCode = vka_gs_list_spv};
    VkShaderModule m;
    if (vk.vkCreateShaderModule(V.dev, &mi, NULL, &m)) return 0;
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"}, .layout = GSL.layout};
    VkResult r = vk.vkCreateComputePipelines(V.dev, VK_NULL_HANDLE, 1, &ci, NULL, &GSL.pipe);
    vk.vkDestroyShaderModule(V.dev, m, NULL);
    if (r) return 0;
    GSL.state = 1;
    VLOG("DM_VK_GS_LIST: depth prepass drawn without its geometry shader, index list written by compute");
    return 1;
}

static int gsl_bind(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *bi, uint32_t *skip) {
    VkBuffer buf; VkDeviceSize off;
    if (!addr || !size || !vka_gpu_addr(addr, size, &buf, &off)) return 0;
    VkDeviceSize al = V.sb_align ? V.sb_align : 1, base = off / al * al;
    *skip = (uint32_t)(off - base);
    *bi = (VkDescriptorBufferInfo){buf, base, (off - base + size + 3) & ~(VkDeviceSize)3};
    return 1;
}

static int gsl_prepare(const vka_dstate *d, const p_draw_idx *di, gsl_job *j) {
    if (!di || di->ind || di->instances > 1 || di->count < 3 || (di->itype != 1 && di->itype != 2) || GSL.n >= GSL_MAX || !gsl_init()) return 0;
    uint32_t isz = di->itype == 1 ? 2 : 4, tris = (uint32_t)di->count / 3, src, cnt, lst;
    uint64_t count_addr = d->b.ssbo[2][0].addr, list_addr = d->b.ssbo[2][2].addr, list_size = d->b.ssbo[2][2].size;
    if ((count_addr & 3) || (list_addr & 3)) return 0;
    if (!gsl_bind(di->ibuf, (uint64_t)tris * 3 * isz, &j->b[0], &src) || !gsl_bind(count_addr, 4, &j->b[1], &cnt) || !gsl_bind(list_addr, list_size, &j->b[2], &lst)) return 0;
    if (src % isz || (cnt & 3) || (lst & 3)) return 0;
    j->pc = (gsl_push){tris, src / isz, di->base_vertex, isz == 2, cnt / 4, lst / 4};
    j->count_addr = count_addr; j->list_addr = list_addr; j->list_size = list_size;
    return 1;
}

static void gsl_queue(const gsl_job *j) {
    GSL.job[GSL.n++] = *j;
    vka_tex_gw_opaque(j->count_addr, 4);
    vka_tex_gw_opaque(j->list_addr, j->list_size);
}

static void gsl_flush(void) {
    if (!GSL.n) return;
    vka_barrier_stages(g_cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    vk.vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_COMPUTE, GSL.pipe);
    for (int i = 0; i < GSL.n; i++) {
        gsl_job *j = &GSL.job[i];
        VkWriteDescriptorSet w[3];
        for (uint32_t k = 0; k < 3; k++) w[k] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = k, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &j->b[k]};
        vk.vkCmdPushDescriptorSetKHR(g_cb, VK_PIPELINE_BIND_POINT_COMPUTE, GSL.layout, 0, 3, w);
        vk.vkCmdPushConstants(g_cb, GSL.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof j->pc, &j->pc);
        vk.vkCmdDispatch(g_cb, (j->pc.tris + 63) / 64, 1, 1);
        vka_gp_note('c', 0x67736c697374ull, 0, (j->pc.tris + 63) / 64);
    }
    vka_barrier_stages(g_cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    GSL.n = 0;
    vka_dyn_invalidate();
}
