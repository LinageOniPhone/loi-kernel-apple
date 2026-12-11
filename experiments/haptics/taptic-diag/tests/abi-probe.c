/* Host ABI probe: prints the uapi values taptic-diag hardcodes (LP64). */
#include <stddef.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sound/asound.h>

#define P(k, v) printf("%s %#lx\n", k, (unsigned long)(v))
int main(void)
{
	P("sizeof_hw_params", sizeof(struct snd_pcm_hw_params));
	P("sizeof_xferi", sizeof(struct snd_xferi));
	P("sizeof_ctl_card_info", sizeof(struct snd_ctl_card_info));
	P("sizeof_ctl_elem_id", sizeof(struct snd_ctl_elem_id));
	P("sizeof_ctl_elem_value", sizeof(struct snd_ctl_elem_value));
	P("offset_card_components", offsetof(struct snd_ctl_card_info, components));
	P("offset_hw_params_rmask", offsetof(struct snd_pcm_hw_params, rmask));
	P("offset_hw_params_fifo_size", offsetof(struct snd_pcm_hw_params, fifo_size));
	P("offset_elem_value_value", offsetof(struct snd_ctl_elem_value, value));
	P("PCM_HW_REFINE", SNDRV_PCM_IOCTL_HW_REFINE);
	P("PCM_HW_PARAMS", SNDRV_PCM_IOCTL_HW_PARAMS);
	P("PCM_PREPARE", SNDRV_PCM_IOCTL_PREPARE);
	P("PCM_DROP", SNDRV_PCM_IOCTL_DROP);
	P("PCM_DRAIN", SNDRV_PCM_IOCTL_DRAIN);
	P("PCM_WRITEI", SNDRV_PCM_IOCTL_WRITEI_FRAMES);
	P("CTL_CARD_INFO", SNDRV_CTL_IOCTL_CARD_INFO);
	P("CTL_ELEM_READ", SNDRV_CTL_IOCTL_ELEM_READ);
	P("CTL_ELEM_WRITE", SNDRV_CTL_IOCTL_ELEM_WRITE);
	return 0;
}
